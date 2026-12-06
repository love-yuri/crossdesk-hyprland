// Native Wayland virtual keyboard injection for compositors that advertise
// zwp_virtual_keyboard_manager_v1 but do not implement the RemoteDesktop
// portal (Hyprland and other wlroots-based desktops).

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <string>

#include "keyboard_capturer.h"

#if defined(CROSSDESK_HAS_WAYLAND_CAPTURER) && CROSSDESK_HAS_WAYLAND_CAPTURER
#include <sys/mman.h>
#include <unistd.h>

#include <linux/input-event-codes.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "virtual-keyboard-unstable-v1-client-protocol.h"
#endif

#include "platform.h"
#include "rd_log.h"

namespace crossdesk {

#if defined(CROSSDESK_HAS_WAYLAND_CAPTURER) && CROSSDESK_HAS_WAYLAND_CAPTURER
namespace {

struct VirtualKeyboardGlobals {
  uint32_t seat_name = 0;
  uint32_t seat_version = 0;
  uint32_t manager_name = 0;
  uint32_t manager_version = 0;
};

void HandleRegistryGlobal(void* data, wl_registry* registry, uint32_t name,
                          const char* interface, uint32_t version) {
  auto* globals = static_cast<VirtualKeyboardGlobals*>(data);
  if (std::strcmp(interface, wl_seat_interface.name) == 0) {
    globals->seat_name = name;
    globals->seat_version = version;
  } else if (std::strcmp(interface,
                         zwp_virtual_keyboard_manager_v1_interface.name) == 0) {
    globals->manager_name = name;
    globals->manager_version = version;
  }
  (void)registry;
}

void HandleRegistryGlobalRemove(void* data, wl_registry* registry,
                                uint32_t name) {
  (void)data;
  (void)registry;
  (void)name;
}

const wl_registry_listener kRegistryListener = {HandleRegistryGlobal,
                                                HandleRegistryGlobalRemove};

uint32_t KeyboardTimeMs() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint32_t>(ts.tv_sec * 1000ULL +
                               static_cast<uint64_t>(ts.tv_nsec) / 1000000ULL);
}

// The compositor requires a keymap before the first key event. Compile a
// default layout once; evdev keycodes resolve inside it like on any keyboard.
// Also reports the xkb modifier masks so modifier keys can be mirrored
// through the modifiers request (Hyprland ignores them on key events).
int CreateDefaultKeymapFd(size_t* size_out, uint32_t* shift_mask,
                          uint32_t* ctrl_mask, uint32_t* alt_mask,
                          uint32_t* logo_mask) {
  xkb_context* context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
  if (!context) return -1;
  xkb_keymap* keymap = xkb_keymap_new_from_names(
      context, nullptr, XKB_KEYMAP_COMPILE_NO_FLAGS);
  if (!keymap) {
    xkb_context_unref(context);
    return -1;
  }
  auto mod_mask = [keymap](const char* name) -> uint32_t {
    const xkb_mod_index_t index = xkb_keymap_mod_get_index(keymap, name);
    return index == XKB_MOD_INVALID ? 0u : (1u << index);
  };
  *shift_mask = mod_mask(XKB_MOD_NAME_SHIFT);
  *ctrl_mask = mod_mask(XKB_MOD_NAME_CTRL);
  *alt_mask = mod_mask(XKB_MOD_NAME_ALT);
  *logo_mask = mod_mask(XKB_MOD_NAME_LOGO);
  const char* text =
      xkb_keymap_get_as_string(keymap, XKB_KEYMAP_FORMAT_TEXT_V1);
  xkb_keymap_unref(keymap);
  xkb_context_unref(context);
  if (!text) return -1;

  const size_t size = std::strlen(text) + 1;
  const int fd = memfd_create("crossdesk-virtual-keymap", MFD_CLOEXEC);
  if (fd < 0) return -1;
  size_t written = 0;
  while (written < size) {
    const ssize_t ret = write(fd, text + written, size - written);
    if (ret < 0) {
      if (errno == EINTR) continue;
      close(fd);
      return -1;
    }
    written += static_cast<size_t>(ret);
  }
  if (lseek(fd, 0, SEEK_SET) < 0) {
    close(fd);
    return -1;
  }
  *size_out = size;
  return fd;
}

// Roles of the evdev modifier keys, used to mirror their state.
constexpr uint32_t kModRoleShift = 1u;
constexpr uint32_t kModRoleCtrl = 2u;
constexpr uint32_t kModRoleAlt = 4u;
constexpr uint32_t kModRoleLogo = 8u;

uint32_t ModifierRole(int evdev_keycode) {
  switch (evdev_keycode) {
    case KEY_LEFTSHIFT:
    case KEY_RIGHTSHIFT:
      return kModRoleShift;
    case KEY_LEFTCTRL:
    case KEY_RIGHTCTRL:
      return kModRoleCtrl;
    case KEY_LEFTALT:
    case KEY_RIGHTALT:
      return kModRoleAlt;
    case KEY_LEFTMETA:
    case KEY_RIGHTMETA:
      return kModRoleLogo;
    default:
      return 0;
  }
}

}  // namespace

bool PlatformKeyboardCapturer::InitWaylandVirtualKeyboard() {
  CleanupWaylandVirtualKeyboard();

  if (!IsWaylandSession()) {
    return false;
  }

  wl_display* display = wl_display_connect(nullptr);
  if (!display) {
    LOG_WARN("Cannot connect to Wayland display for virtual keyboard");
    return false;
  }

  wl_registry* registry = wl_display_get_registry(display);
  VirtualKeyboardGlobals globals;
  wl_registry_add_listener(registry, &kRegistryListener, &globals);
  if (wl_display_roundtrip(display) < 0) {
    LOG_WARN("Wayland registry roundtrip failed for virtual keyboard");
    wl_registry_destroy(registry);
    wl_display_disconnect(display);
    return false;
  }

  if (globals.manager_name == 0 || globals.seat_name == 0) {
    LOG_INFO(
        "Compositor does not advertise zwp_virtual_keyboard_manager_v1 and "
        "wl_seat; virtual keyboard unavailable");
    wl_registry_destroy(registry);
    wl_display_disconnect(display);
    return false;
  }

  auto* seat = static_cast<wl_seat*>(wl_registry_bind(
      registry, globals.seat_name, &wl_seat_interface,
      std::min(globals.seat_version, 7u)));
  auto* manager = static_cast<zwp_virtual_keyboard_manager_v1*>(
      wl_registry_bind(registry, globals.manager_name,
                       &zwp_virtual_keyboard_manager_v1_interface,
                       std::min(globals.manager_version, 1u)));
  auto* keyboard =
      zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(manager, seat);

  size_t keymap_size = 0;
  uint32_t shift_mask = 0;
  uint32_t ctrl_mask = 0;
  uint32_t alt_mask = 0;
  uint32_t logo_mask = 0;
  const int keymap_fd =
      CreateDefaultKeymapFd(&keymap_size, &shift_mask, &ctrl_mask, &alt_mask,
                            &logo_mask);
  if (keymap_fd < 0) {
    LOG_ERROR("Failed to build the virtual keyboard keymap");
    zwp_virtual_keyboard_v1_destroy(keyboard);
    zwp_virtual_keyboard_manager_v1_destroy(manager);
    wl_seat_destroy(seat);
    wl_registry_destroy(registry);
    wl_display_disconnect(display);
    return false;
  }
  // XKB_V1 = 1, the same format wl_keyboard.keymap uses.
  zwp_virtual_keyboard_v1_keymap(keyboard, 1, keymap_fd,
                                 static_cast<uint32_t>(keymap_size));

  if (wl_display_roundtrip(display) < 0) {
    LOG_WARN("Failed to create Wayland virtual keyboard");
    close(keymap_fd);
    zwp_virtual_keyboard_v1_destroy(keyboard);
    zwp_virtual_keyboard_manager_v1_destroy(manager);
    wl_seat_destroy(seat);
    wl_registry_destroy(registry);
    wl_display_disconnect(display);
    return false;
  }

  {
    std::lock_guard<std::mutex> lock(virtual_keyboard_mutex_);
    virtual_display_ = display;
    virtual_registry_ = registry;
    virtual_seat_ = seat;
    virtual_keyboard_manager_ = manager;
    virtual_keyboard_ = keyboard;
    virtual_keymap_fd_ = keymap_fd;
    virtual_shift_mask_ = shift_mask;
    virtual_ctrl_mask_ = ctrl_mask;
    virtual_alt_mask_ = alt_mask;
    virtual_logo_mask_ = logo_mask;
    virtual_pressed_mods_ = 0;
    use_wayland_virtual_ = true;
  }

  LOG_INFO("Keyboard controller initialized with Wayland virtual keyboard "
           "backend");
  return true;
}

void PlatformKeyboardCapturer::CleanupWaylandVirtualKeyboard() {
  std::lock_guard<std::mutex> lock(virtual_keyboard_mutex_);
  use_wayland_virtual_ = false;
  if (virtual_keyboard_) {
    zwp_virtual_keyboard_v1_destroy(virtual_keyboard_);
    virtual_keyboard_ = nullptr;
  }
  if (virtual_keyboard_manager_) {
    zwp_virtual_keyboard_manager_v1_destroy(virtual_keyboard_manager_);
    virtual_keyboard_manager_ = nullptr;
  }
  if (virtual_seat_) {
    wl_seat_destroy(virtual_seat_);
    virtual_seat_ = nullptr;
  }
  if (virtual_registry_) {
    wl_registry_destroy(virtual_registry_);
    virtual_registry_ = nullptr;
  }
  if (virtual_display_) {
    wl_display_disconnect(virtual_display_);
    virtual_display_ = nullptr;
  }
  if (virtual_keymap_fd_ >= 0) {
    close(virtual_keymap_fd_);
    virtual_keymap_fd_ = -1;
  }
  virtual_shift_mask_ = 0;
  virtual_ctrl_mask_ = 0;
  virtual_alt_mask_ = 0;
  virtual_logo_mask_ = 0;
  virtual_pressed_mods_ = 0;
}

bool PlatformKeyboardCapturer::SendVirtualKeyboardKey(int evdev_keycode,
                                                       uint32_t state) {
  if (evdev_keycode < 0) return false;
  std::lock_guard<std::mutex> lock(virtual_keyboard_mutex_);
  if (!virtual_keyboard_ || !virtual_display_) return false;

  // Hyprland updates xkb modifier state only for physical keyboards and
  // explicit modifiers requests; mirror modifier keys here so chords like
  // Ctrl+V reach the focused client with the right modifier mask.
  const uint32_t role = ModifierRole(evdev_keycode);
  if (role != 0) {
    if (state != 0) {
      virtual_pressed_mods_ |= role;
    } else {
      virtual_pressed_mods_ &= ~role;
    }
    uint32_t mask = 0;
    if ((virtual_pressed_mods_ & kModRoleShift) && virtual_shift_mask_) {
      mask |= virtual_shift_mask_;
    }
    if ((virtual_pressed_mods_ & kModRoleCtrl) && virtual_ctrl_mask_) {
      mask |= virtual_ctrl_mask_;
    }
    if ((virtual_pressed_mods_ & kModRoleAlt) && virtual_alt_mask_) {
      mask |= virtual_alt_mask_;
    }
    if ((virtual_pressed_mods_ & kModRoleLogo) && virtual_logo_mask_) {
      mask |= virtual_logo_mask_;
    }
    zwp_virtual_keyboard_v1_modifiers(virtual_keyboard_, mask, 0, 0, 0);
  }

  zwp_virtual_keyboard_v1_key(
      virtual_keyboard_, KeyboardTimeMs(), static_cast<uint32_t>(evdev_keycode),
      state);
  if (wl_display_flush(virtual_display_) < 0) {
    LOG_ERROR("Wayland virtual keyboard flush failed: {}", errno);
    return false;
  }
  return true;
}

#else  // !CROSSDESK_HAS_WAYLAND_CAPTURER

bool PlatformKeyboardCapturer::InitWaylandVirtualKeyboard() { return false; }
void PlatformKeyboardCapturer::CleanupWaylandVirtualKeyboard() {}
bool PlatformKeyboardCapturer::SendVirtualKeyboardKey(int, uint32_t) {
  return false;
}

#endif

}  // namespace crossdesk
