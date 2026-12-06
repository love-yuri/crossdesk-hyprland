#include "keyboard_text_selection.h"

#include <X11/Xatom.h>
#include <X11/Xlib.h>

#include <cerrno>
#include <cstring>

#include "platform.h"
#include "rd_log.h"

#if defined(CROSSDESK_HAS_WAYLAND_CAPTURER) && CROSSDESK_HAS_WAYLAND_CAPTURER
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <wayland-client.h>

#include "wlr-data-control-unstable-v1-client-protocol.h"
#endif

namespace crossdesk {
namespace {

constexpr int kClipboard = 0;
constexpr int kUtf8 = 1;
constexpr int kText = 2;
constexpr int kString = 3;
constexpr int kTargets = 4;
constexpr int kTimestamp = 5;
constexpr int kAtomCount = 6;

const char* kAtomNames[kAtomCount] = {
    "CLIPBOARD", "UTF8_STRING", "TEXT", "STRING", "TARGETS", "TIMESTAMP"};

#if defined(CROSSDESK_HAS_WAYLAND_CAPTURER) && CROSSDESK_HAS_WAYLAND_CAPTURER

// Native Wayland clipboard ownership through wlr-data-control (the same
// protocol clipboard managers such as cliphist use). Unlike the X11 bridge,
// Hyprland imports this selection regardless of which surface has focus.
class WaylandClipboard {
 public:
  static WaylandClipboard& Instance() {
    // Leaked on purpose: the event thread runs for the process lifetime.
    static WaylandClipboard* instance = new WaylandClipboard();
    return *instance;
  }

  bool SetText(const std::string& text) {
    if (text.empty()) return false;
    std::lock_guard<std::mutex> set_guard(set_mutex_);
    if (!EnsureStarted()) return false;
    {
      std::lock_guard<std::mutex> text_guard(text_mutex_);
      text_ = text;
    }
    const char byte = 1;
    const ssize_t written = write(wake_pipe_[1], &byte, 1);
    if (written < 0 && errno != EAGAIN) {
      LOG_WARN("Cannot wake the Wayland clipboard thread: {}", errno);
      return false;
    }
    return true;
  }

 private:
  bool EnsureStarted() {
    if (started_) return !failed_;
    if (failed_) return false;

    if (pipe(wake_pipe_) != 0) {
      failed_ = true;
      return false;
    }
    fcntl(wake_pipe_[0], F_SETFL, O_NONBLOCK);
    fcntl(wake_pipe_[1], F_SETFL, O_NONBLOCK);

    wl_display* display = wl_display_connect(nullptr);
    if (!display) {
      LOG_WARN("Cannot connect to Wayland display for clipboard text input");
      ClosePipes();
      failed_ = true;
      return false;
    }
    wl_registry* registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &kRegistryListener, this);
    if (wl_display_roundtrip(display) < 0 || !manager_ || !seat_) {
      LOG_WARN("Wayland data-control globals unavailable");
      wl_registry_destroy(registry);
      wl_display_disconnect(display);
      ClosePipes();
      failed_ = true;
      return false;
    }
    device_ = zwlr_data_control_manager_v1_get_data_device(manager_, seat_);
    zwlr_data_control_device_v1_add_listener(device_, &kDeviceListener, this);
    if (wl_display_roundtrip(display) < 0) {
      LOG_WARN("Wayland data-control device setup failed");
      Cleanup(display, registry);
      ClosePipes();
      failed_ = true;
      return false;
    }

    display_ = display;
    registry_ = registry;
    started_ = true;
    thread_ = std::thread([this] { Run(); });
    LOG_INFO("Wayland data-control clipboard text input ready");
    return true;
  }

  static void Cleanup(wl_display* display, wl_registry* registry) {
    wl_registry_destroy(registry);
    wl_display_disconnect(display);
  }

  void ClosePipes() {
    if (wake_pipe_[0] >= 0) close(wake_pipe_[0]);
    if (wake_pipe_[1] >= 0) close(wake_pipe_[1]);
    wake_pipe_[0] = wake_pipe_[1] = -1;
  }

  // --- wayland listeners (event thread only) ---

  static void HandleRegistryGlobal(void* data, wl_registry* registry,
                                   uint32_t name, const char* interface,
                                   uint32_t version) {
    auto* self = static_cast<WaylandClipboard*>(data);
    if (std::strcmp(interface, zwlr_data_control_manager_v1_interface.name) ==
        0) {
      self->manager_ = static_cast<zwlr_data_control_manager_v1*>(
          wl_registry_bind(registry, name,
                           &zwlr_data_control_manager_v1_interface,
                           version > 2 ? 2 : version));
    } else if (std::strcmp(interface, wl_seat_interface.name) == 0) {
      self->seat_ = static_cast<wl_seat*>(
          wl_registry_bind(registry, name, &wl_seat_interface,
                           version > 7 ? 7 : version));
    }
  }

  static void HandleRegistryGlobalRemove(void* data, wl_registry* registry,
                                         uint32_t name) {
    (void)data;
    (void)registry;
    (void)name;
  }

  static void HandleSourceSend(void* data,
                               zwlr_data_control_source_v1* source,
                               const char* mime_type, int32_t fd) {
    (void)source;
    (void)mime_type;
    auto* self = static_cast<WaylandClipboard*>(data);
    std::string text;
    {
      std::lock_guard<std::mutex> text_guard(self->text_mutex_);
      text = self->text_;
    }
    size_t offset = 0;
    while (offset < text.size()) {
      const ssize_t written =
          write(fd, text.data() + offset, text.size() - offset);
      if (written < 0) {
        if (errno == EINTR) continue;
        break;
      }
      offset += static_cast<size_t>(written);
    }
    close(fd);
  }

  static void HandleSourceCancelled(void* data,
                                    zwlr_data_control_source_v1* source) {
    auto* self = static_cast<WaylandClipboard*>(data);
    zwlr_data_control_source_v1_destroy(source);
    if (self->source_ == source) self->source_ = nullptr;
  }

  static void HandleDataOffer(void* data, zwlr_data_control_device_v1* device,
                              zwlr_data_control_offer_v1* offer) {
    (void)device;
    auto* self = static_cast<WaylandClipboard*>(data);
    // The same offer is referenced by both selection and primary_selection;
    // only retire the previous one once its replacement arrives.
    if (self->offer_) zwlr_data_control_offer_v1_destroy(self->offer_);
    self->offer_ = offer;
    zwlr_data_control_offer_v1_add_listener(offer, &kOfferListener, data);
  }

  static void HandleOfferMime(void* data, zwlr_data_control_offer_v1* offer,
                              const char* mime_type) {
    (void)data;
    (void)offer;
    (void)mime_type;
  }

  static void HandleSelection(void* data, zwlr_data_control_device_v1* device,
                              zwlr_data_control_offer_v1* offer) {
    // Incoming selections are never read; the offer stays alive until its
    // replacement arrives so primary_selection can still reference it.
    (void)data;
    (void)device;
    (void)offer;
  }

  static void HandleDeviceFinished(void* data,
                                   zwlr_data_control_device_v1* device) {
    auto* self = static_cast<WaylandClipboard*>(data);
    if (self->offer_) {
      zwlr_data_control_offer_v1_destroy(self->offer_);
      self->offer_ = nullptr;
    }
    zwlr_data_control_device_v1_destroy(device);
    if (self->device_ == device) self->device_ = nullptr;
  }

  // Runs on the event thread: create a fresh source when the previous one
  // was cancelled. The current source reads text_ live on every paste.
  void Publish() {
    if (!manager_ || !device_ || source_) return;
    source_ = zwlr_data_control_manager_v1_create_data_source(manager_);
    zwlr_data_control_source_v1_add_listener(source_, &kSourceListener, this);
    zwlr_data_control_source_v1_offer(source_, "text/plain;charset=utf-8");
    zwlr_data_control_source_v1_offer(source_, "text/plain");
    zwlr_data_control_source_v1_offer(source_, "UTF8_STRING");
    zwlr_data_control_device_v1_set_selection(device_, source_);
  }

  void Run() {
    auto* display = display_;
    const int wl_fd = wl_display_get_fd(display);
    for (;;) {
      if (wl_display_dispatch_pending(display) < 0) break;
      if (wl_display_flush(display) < 0 && errno != EAGAIN) break;

      pollfd fds[2] = {{wl_fd, POLLIN, 0}, {wake_pipe_[0], POLLIN, 0}};
      const int ret = poll(fds, 2, -1);
      if (ret < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) break;
      if (fds[0].revents & POLLIN) {
        if (wl_display_prepare_read(display) != 0) {
          if (wl_display_dispatch_pending(display) < 0) break;
        } else {
          if (wl_display_read_events(display) < 0) break;
          if (wl_display_dispatch_pending(display) < 0) break;
        }
      }
      if (fds[1].revents & POLLIN) {
        char buffer[64];
        while (read(wake_pipe_[0], buffer, sizeof(buffer)) > 0) {
        }
        Publish();
      }
    }
    LOG_WARN("Wayland clipboard event loop stopped");
  }

  static const wl_registry_listener kRegistryListener;
  static const zwlr_data_control_source_v1_listener kSourceListener;
  static const zwlr_data_control_device_v1_listener kDeviceListener;
  static const zwlr_data_control_offer_v1_listener kOfferListener;

  std::mutex set_mutex_;
  std::mutex text_mutex_;
  std::string text_;
  std::thread thread_;
  int wake_pipe_[2] = {-1, -1};
  bool started_ = false;
  bool failed_ = false;
  wl_display* display_ = nullptr;
  wl_registry* registry_ = nullptr;
  zwlr_data_control_manager_v1* manager_ = nullptr;
  wl_seat* seat_ = nullptr;
  zwlr_data_control_device_v1* device_ = nullptr;
  zwlr_data_control_source_v1* source_ = nullptr;
  zwlr_data_control_offer_v1* offer_ = nullptr;
};

const wl_registry_listener WaylandClipboard::kRegistryListener = {
    WaylandClipboard::HandleRegistryGlobal,
    WaylandClipboard::HandleRegistryGlobalRemove};

const zwlr_data_control_source_v1_listener
    WaylandClipboard::kSourceListener = {
        WaylandClipboard::HandleSourceSend,
        WaylandClipboard::HandleSourceCancelled,
};

const zwlr_data_control_device_v1_listener WaylandClipboard::kDeviceListener = {
    WaylandClipboard::HandleDataOffer,
    WaylandClipboard::HandleSelection,
    WaylandClipboard::HandleDeviceFinished,
#if defined(WLR_DATA_CONTROL_UNSTABLE_V1_CLIENT_PROTOCOL_H) && \
    defined(ZWLR_DATA_CONTROL_DEVICE_V1_PRIMARY_SELECTION_SINCE_VERSION)
    WaylandClipboard::HandleSelection,  // primary_selection (v2)
#endif
};

const zwlr_data_control_offer_v1_listener WaylandClipboard::kOfferListener = {
    WaylandClipboard::HandleOfferMime,
};

#endif  // CROSSDESK_HAS_WAYLAND_CAPTURER

}  // namespace

KeyboardTextSelection& KeyboardTextSelection::Instance() {
  // Leaked on purpose: the selection must survive across input sessions and
  // XNextEvent has no portable interruption at process exit.
  static KeyboardTextSelection* instance = new KeyboardTextSelection();
  return *instance;
}

bool KeyboardTextSelection::SetText(const std::string& text) {
  if (text.empty()) return false;

#if defined(CROSSDESK_HAS_WAYLAND_CAPTURER) && CROSSDESK_HAS_WAYLAND_CAPTURER
  if (IsWaylandSession()) {
    if (WaylandClipboard::Instance().SetText(text)) return true;
    LOG_WARN(
        "Wayland clipboard unavailable; falling back to the X11 selection");
  }
#endif

  std::lock_guard<std::mutex> set_guard(set_mutex_);
  if (!EnsureStartedLocked()) return false;

  {
    std::lock_guard<std::mutex> text_guard(text_mutex_);
    text_ = text;
  }

  auto* display = static_cast<Display*>(display_);
  XSetSelectionOwner(display, static_cast<Atom>(atom_clipboard_),
                     static_cast<Window>(window_),
                     static_cast<Time>(owner_time_));
  XFlush(display);
  const bool owned =
      XGetSelectionOwner(display, static_cast<Atom>(atom_clipboard_)) ==
      static_cast<Window>(window_);
  if (!owned) {
    LOG_WARN("X11 clipboard ownership was not granted for text input");
  }
  return owned;
}

bool KeyboardTextSelection::EnsureStartedLocked() {
  if (started_) return display_ != nullptr;

  XInitThreads();
  Display* display = XOpenDisplay(nullptr);
  if (!display) {
    LOG_WARN("Cannot open X display for clipboard text input");
    return false;
  }

  const Window window = XCreateSimpleWindow(display, DefaultRootWindow(display),
                                            -100, -100, 1, 1, 0, 0, 0);
  XSelectInput(display, window, PropertyChangeMask);

  Atom atoms[kAtomCount];
  for (int i = 0; i < kAtomCount; ++i) {
    atoms[i] = XInternAtom(display, kAtomNames[i], False);
  }

  // Grab a real timestamp before taking ownership: clipboard managers and
  // some toolkits reject CurrentTime in the TIMESTAMP target.
  const Atom stamp =
      XInternAtom(display, "CROSSDESK_TEXT_INPUT_TIME", False);
  const char marker = 't';
  XChangeProperty(display, window, stamp, XA_STRING, 8, PropModeReplace,
                  reinterpret_cast<const unsigned char*>(&marker), 1);
  Time owner_time = CurrentTime;
  for (;;) {
    XEvent event;
    XNextEvent(display, &event);
    if (event.type == PropertyNotify && event.xproperty.window == window &&
        event.xproperty.atom == stamp) {
      owner_time = event.xproperty.time;
      break;
    }
  }
  XDeleteProperty(display, window, stamp);

  display_ = display;
  window_ = window;
  owner_time_ = owner_time;
  atom_clipboard_ = atoms[kClipboard];
  atom_utf8_ = atoms[kUtf8];
  atom_text_ = atoms[kText];
  atom_string_ = atoms[kString];
  atom_targets_ = atoms[kTargets];
  atom_timestamp_ = atoms[kTimestamp];
  started_ = true;
  thread_ = std::thread([this] { Run(); });
  LOG_INFO("X11 clipboard text input owner ready");
  return true;
}

void KeyboardTextSelection::Run() {
  auto* display = static_cast<Display*>(display_);
  for (;;) {
    XEvent event;
    XNextEvent(display, &event);
    if (event.type == SelectionRequest) {
      HandleRequest(&event.xselectionrequest);
    }
    // SelectionClear: another client copied something new. The next text
    // commit re-acquires ownership through SetText.
  }
}

void KeyboardTextSelection::HandleRequest(void* request) {
  auto* req = static_cast<XSelectionRequestEvent*>(request);
  auto* display = static_cast<Display*>(display_);

  XSelectionEvent reply{};
  reply.type = SelectionNotify;
  reply.display = req->display;
  reply.requestor = req->requestor;
  reply.selection = req->selection;
  reply.target = req->target;
  reply.time = req->time;
  reply.property = req->property != None ? req->property : req->target;

  Atom type = None;
  int format = 0;
  unsigned char* data = nullptr;
  unsigned long length = 0;
  Atom targets[kAtomCount];
  std::string text;

  if (req->target == static_cast<Atom>(atom_targets_)) {
    targets[kClipboard] = static_cast<Atom>(atom_clipboard_);
    targets[kUtf8] = static_cast<Atom>(atom_utf8_);
    targets[kText] = static_cast<Atom>(atom_text_);
    targets[kString] = static_cast<Atom>(atom_string_);
    targets[kTargets] = static_cast<Atom>(atom_targets_);
    targets[kTimestamp] = static_cast<Atom>(atom_timestamp_);
    type = XA_ATOM;
    format = 32;
    data = reinterpret_cast<unsigned char*>(targets);
    length = kAtomCount;
  } else if (req->target == static_cast<Atom>(atom_timestamp_)) {
    type = XA_INTEGER;
    format = 32;
    data = reinterpret_cast<unsigned char*>(&owner_time_);
    length = 1;
  } else if (req->target == static_cast<Atom>(atom_utf8_) ||
             req->target == static_cast<Atom>(atom_text_) ||
             req->target == static_cast<Atom>(atom_string_)) {
    {
      std::lock_guard<std::mutex> text_guard(text_mutex_);
      text = text_;
    }
    type = req->target;
    format = 8;
    data = reinterpret_cast<unsigned char*>(text.data());
    length = text.size();
  } else {
    // Unsupported target (e.g. image formats): refuse the conversion.
    reply.property = None;
  }

  if (reply.property != None && data) {
    XChangeProperty(display, req->requestor, reply.property, type, format,
                    PropModeReplace, data, length);
  }
  XSendEvent(display, req->requestor, False, 0,
             reinterpret_cast<XEvent*>(&reply));
  XFlush(display);
}

}  // namespace crossdesk
