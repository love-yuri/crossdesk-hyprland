// Native Wayland virtual pointer injection for compositors that advertise
// zwlr_virtual_pointer_manager_v1 but do not implement the RemoteDesktop
// portal (Hyprland and other wlroots-based desktops).

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <ctime>

#include "mouse_controller.h"

#if defined(CROSSDESK_HAS_WAYLAND_CAPTURER) && CROSSDESK_HAS_WAYLAND_CAPTURER
#include <wayland-client.h>

#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"
#endif

#include "platform.h"
#include "rd_log.h"

namespace crossdesk {

#if defined(CROSSDESK_HAS_WAYLAND_CAPTURER) && CROSSDESK_HAS_WAYLAND_CAPTURER
namespace {

struct VirtualPointerGlobals {
  uint32_t seat_name = 0;
  uint32_t seat_version = 0;
  uint32_t manager_name = 0;
  uint32_t manager_version = 0;
};

void HandleRegistryGlobal(void* data, wl_registry* registry, uint32_t name,
                          const char* interface, uint32_t version) {
  auto* globals = static_cast<VirtualPointerGlobals*>(data);
  if (std::strcmp(interface, wl_seat_interface.name) == 0) {
    globals->seat_name = name;
    globals->seat_version = version;
  } else if (std::strcmp(interface,
                         zwlr_virtual_pointer_manager_v1_interface.name) == 0) {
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

uint32_t PointerTimeMs() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint32_t>(ts.tv_sec * 1000ULL +
                               static_cast<uint64_t>(ts.tv_nsec) / 1000000ULL);
}

}  // namespace

bool PlatformMouseController::InitWaylandVirtualPointer() {
  CleanupWaylandVirtualPointer();

  if (!IsWaylandSession()) {
    return false;
  }

  wl_display* display = wl_display_connect(nullptr);
  if (!display) {
    LOG_WARN("Cannot connect to Wayland display for virtual pointer");
    return false;
  }

  wl_registry* registry = wl_display_get_registry(display);
  VirtualPointerGlobals globals;
  wl_registry_add_listener(registry, &kRegistryListener, &globals);
  if (wl_display_roundtrip(display) < 0) {
    LOG_WARN("Wayland registry roundtrip failed for virtual pointer");
    wl_registry_destroy(registry);
    wl_display_disconnect(display);
    return false;
  }

  if (globals.manager_name == 0) {
    LOG_INFO(
        "Compositor does not advertise zwlr_virtual_pointer_manager_v1; "
        "virtual pointer unavailable");
    wl_registry_destroy(registry);
    wl_display_disconnect(display);
    return false;
  }

  wl_seat* seat = nullptr;
  if (globals.seat_name != 0) {
    seat = static_cast<wl_seat*>(wl_registry_bind(
        registry, globals.seat_name, &wl_seat_interface,
        std::min(globals.seat_version, 7u)));
  }
  auto* manager = static_cast<zwlr_virtual_pointer_manager_v1*>(
      wl_registry_bind(registry, globals.manager_name,
                       &zwlr_virtual_pointer_manager_v1_interface,
                       std::min(globals.manager_version, 2u)));
  auto* pointer = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(
      manager, seat);

  if (wl_display_roundtrip(display) < 0) {
    LOG_WARN("Failed to create Wayland virtual pointer");
    zwlr_virtual_pointer_v1_destroy(pointer);
    zwlr_virtual_pointer_manager_v1_destroy(manager);
    if (seat) wl_seat_destroy(seat);
    wl_registry_destroy(registry);
    wl_display_disconnect(display);
    return false;
  }

  {
    std::lock_guard<std::mutex> lock(virtual_pointer_mutex_);
    virtual_display_ = display;
    virtual_registry_ = registry;
    virtual_seat_ = seat;
    virtual_pointer_manager_ = manager;
    virtual_pointer_ = pointer;
    use_wayland_virtual_ = true;
    // Absolute motion is always available on the native protocol; reuse the
    // pixel-mode bookkeeping of the portal path.
    wayland_absolute_mode_ = WaylandAbsoluteMode::kPixels;
    wayland_absolute_disabled_logged_ = false;
    last_display_index_ = -1;
    last_norm_x_ = -1.0;
    last_norm_y_ = -1.0;
  }

  LOG_INFO("Mouse controller initialized with Wayland virtual pointer backend");
  return true;
}

void PlatformMouseController::CleanupWaylandVirtualPointer() {
  std::lock_guard<std::mutex> lock(virtual_pointer_mutex_);
  use_wayland_virtual_ = false;
  if (virtual_pointer_) {
    zwlr_virtual_pointer_v1_destroy(virtual_pointer_);
    virtual_pointer_ = nullptr;
  }
  if (virtual_pointer_manager_) {
    zwlr_virtual_pointer_manager_v1_destroy(virtual_pointer_manager_);
    virtual_pointer_manager_ = nullptr;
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
}

bool PlatformMouseController::SendVirtualPointerMotion(double dx, double dy) {
  std::lock_guard<std::mutex> lock(virtual_pointer_mutex_);
  if (!virtual_pointer_ || !virtual_display_) return false;
  zwlr_virtual_pointer_v1_motion(
      virtual_pointer_, PointerTimeMs(), wl_fixed_from_double(dx),
      wl_fixed_from_double(dy));
  zwlr_virtual_pointer_v1_frame(virtual_pointer_);
  if (wl_display_flush(virtual_display_) < 0) {
    LOG_ERROR("Wayland virtual pointer flush failed: {}", errno);
    return false;
  }
  return true;
}

bool PlatformMouseController::SendVirtualPointerAbsolute(double frac_x,
                                                         double frac_y) {
  std::lock_guard<std::mutex> lock(virtual_pointer_mutex_);
  if (!virtual_pointer_ || !virtual_display_) return false;
  // Hyprland normalizes x/x_extent and maps the fraction across the whole
  // monitor layout, so any consistent extent pair works.
  constexpr double kExtent = 65535.0;
  const auto x = static_cast<uint32_t>(
      std::clamp(frac_x, 0.0, 1.0) * kExtent + 0.5);
  const auto y = static_cast<uint32_t>(
      std::clamp(frac_y, 0.0, 1.0) * kExtent + 0.5);
  zwlr_virtual_pointer_v1_motion_absolute(
      virtual_pointer_, PointerTimeMs(), x, y,
      static_cast<uint32_t>(kExtent), static_cast<uint32_t>(kExtent));
  zwlr_virtual_pointer_v1_frame(virtual_pointer_);
  if (wl_display_flush(virtual_display_) < 0) {
    LOG_ERROR("Wayland virtual pointer flush failed: {}", errno);
    return false;
  }
  return true;
}

bool PlatformMouseController::SendVirtualPointerButton(int button,
                                                       uint32_t state) {
  std::lock_guard<std::mutex> lock(virtual_pointer_mutex_);
  if (!virtual_pointer_ || !virtual_display_) return false;
  zwlr_virtual_pointer_v1_button(virtual_pointer_, PointerTimeMs(),
                                      static_cast<uint32_t>(button), state);
  zwlr_virtual_pointer_v1_frame(virtual_pointer_);
  if (wl_display_flush(virtual_display_) < 0) {
    LOG_ERROR("Wayland virtual pointer flush failed: {}", errno);
    return false;
  }
  return true;
}

bool PlatformMouseController::SendVirtualPointerAxisDiscrete(uint32_t axis,
                                                             int32_t steps) {
  std::lock_guard<std::mutex> lock(virtual_pointer_mutex_);
  if (!virtual_pointer_ || !virtual_display_) return false;
  const uint32_t time = PointerTimeMs();
  // wl_pointer axis: 0 vertical, 1 horizontal; wheel source detents are ten
  // touchpad units each, matching what compositors expect alongside discrete.
  zwlr_virtual_pointer_v1_axis_source(virtual_pointer_,
                                           WL_POINTER_AXIS_SOURCE_WHEEL);
  zwlr_virtual_pointer_v1_axis_discrete(
      virtual_pointer_, time, axis,
      wl_fixed_from_double(static_cast<double>(steps) * 10.0), steps);
  zwlr_virtual_pointer_v1_axis_stop(virtual_pointer_, time, axis);
  zwlr_virtual_pointer_v1_frame(virtual_pointer_);
  if (wl_display_flush(virtual_display_) < 0) {
    LOG_ERROR("Wayland virtual pointer flush failed: {}", errno);
    return false;
  }
  return true;
}

#else  // !CROSSDESK_HAS_WAYLAND_CAPTURER

bool PlatformMouseController::InitWaylandVirtualPointer() { return false; }
void PlatformMouseController::CleanupWaylandVirtualPointer() {}
bool PlatformMouseController::SendVirtualPointerMotion(double, double) {
  return false;
}
bool PlatformMouseController::SendVirtualPointerAbsolute(double, double) {
  return false;
}
bool PlatformMouseController::SendVirtualPointerButton(int, uint32_t) {
  return false;
}
bool PlatformMouseController::SendVirtualPointerAxisDiscrete(uint32_t,
                                                             int32_t) {
  return false;
}

#endif

}  // namespace crossdesk
