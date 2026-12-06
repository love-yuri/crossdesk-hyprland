/*
 * @Author: DI JUNKUN
 * @Date: 2024-11-22
 * Copyright (c) 2024 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _KEYBOARD_CAPTURER_H_
#define _KEYBOARD_CAPTURER_H_

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "captured_key_press.h"
#include "device_controller.h"

struct DBusConnection;
struct DBusMessageIter;
struct _XDisplay;
struct wl_display;
struct wl_registry;
struct wl_seat;
struct zwp_virtual_keyboard_manager_v1;
struct zwp_virtual_keyboard_v1;

namespace crossdesk {

class PlatformKeyboardCapturer final : public KeyboardCapturer {
 public:
  PlatformKeyboardCapturer();
  virtual ~PlatformKeyboardCapturer();

 public:
  virtual int Hook(OnKeyAction on_key_action, void* user_ptr);
  virtual int Unhook();
  void SetExpectedFocus(unsigned long window) { expected_focus_ = window; }
  bool IsHookActive() const override { return running_.load(); }
  virtual int SendKeyboardCommand(int key_code, bool is_down,
                                  uint32_t scan_code = 0,
                                  bool extended = false);
  // Committed IME text (Chinese, emoji, ...) is published on the clipboard
  // and pasted with Ctrl+V; keycode injection cannot express arbitrary UTF-8.
  bool SupportsTextInput() const override { return true; }
  int SendTextCommand(const std::string& text) override;

 private:
  int InjectControlV();
  struct RawKeyPress {
    unsigned long time = 0;
    int source_id = 0;
  };
  bool RefreshXTestDevices();
  void CaptureKey(int source_id, int x11_keycode, bool is_down, uint32_t time);
  void ObserveKeyRelease(int source_id, int x11_keycode, uint32_t time);
  void ReleaseDeviceKeys(int source_id);
  void ForwardRelease(const KeyboardKey& key);
  void RunCapture();

  bool InitWaylandPortal();
  void CleanupWaylandPortal();
  // Compositors without a RemoteDesktop portal implementation (Hyprland)
  // still advertise the virtual keyboard protocol.
  bool InitWaylandVirtualKeyboard();
  void CleanupWaylandVirtualKeyboard();
  bool SendVirtualKeyboardKey(int evdev_keycode, uint32_t state);
  bool UseWaylandBackend() const {
    return use_wayland_portal_ || use_wayland_virtual_;
  }
  int SendWaylandKeyboardCommand(int key_code, bool is_down, uint32_t scan_code,
                                 bool extended);
  bool NotifyWaylandKeyboardKeysym(int keysym, uint32_t state);
  bool NotifyWaylandKeyboardKeycode(int keycode, uint32_t state);
  bool SendWaylandPortalVoidCall(const char* method_name,
                                 const std::function<void(DBusMessageIter*)>&
                                     append_args);

 private:
  _XDisplay* display_;
  // Capture owns a separate connection, including its XKB event queue.
  _XDisplay* capture_display_ = nullptr;
  unsigned long expected_focus_ = 0;
  unsigned long capture_focus_ = 0;
  bool capture_has_focus_ = false;
  int xi_opcode_ = 0;
  int xkb_event_base_ = 0;
  OnKeyAction on_key_action_ = nullptr;
  void* user_ptr_ = nullptr;
  std::unordered_set<int> xtest_devices_;
  std::unordered_map<uint64_t, CapturedKeyPress<uint32_t>> captured_keys_;
  std::array<RawKeyPress, 256> raw_presses_{};
  std::atomic<bool> running_;
  std::thread event_thread_;
  std::mutex x11_injection_mutex_;
  bool x11_xtest_available_ = false;
  bool use_wayland_portal_ = false;
  bool use_wayland_virtual_ = false;
  bool wayland_init_attempted_ = false;
  std::mutex virtual_keyboard_mutex_;
  wl_display* virtual_display_ = nullptr;
  wl_registry* virtual_registry_ = nullptr;
  wl_seat* virtual_seat_ = nullptr;
  zwp_virtual_keyboard_manager_v1* virtual_keyboard_manager_ = nullptr;
  zwp_virtual_keyboard_v1* virtual_keyboard_ = nullptr;
  int virtual_keymap_fd_ = -1;
  // Hyprland does not update xkb modifier state from virtual key events;
  // modifier masks are mirrored through the modifiers request instead.
  uint32_t virtual_shift_mask_ = 0;
  uint32_t virtual_ctrl_mask_ = 0;
  uint32_t virtual_alt_mask_ = 0;
  uint32_t virtual_logo_mask_ = 0;
  uint32_t virtual_pressed_mods_ = 0;
  DBusConnection* dbus_connection_ = nullptr;
  std::string wayland_session_handle_;
};
}  // namespace crossdesk
#endif
