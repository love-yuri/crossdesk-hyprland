/*
 * X11 CLIPBOARD owner used to deliver committed IME text (Chinese, etc.).
 *
 * The remote controller sends non-ASCII text as a text_input action; the host
 * publishes it on the clipboard and injects Ctrl+V. On Wayland, Hyprland's
 * XWM bridges X11 selections to native clients, so this works for both X11
 * and Wayland-native focus targets.
 */

#ifndef _KEYBOARD_TEXT_SELECTION_H_
#define _KEYBOARD_TEXT_SELECTION_H_

#include <atomic>
#include <mutex>
#include <string>
#include <thread>

namespace crossdesk {

class KeyboardTextSelection {
 public:
  static KeyboardTextSelection& Instance();

  // Publish text as the current CLIPBOARD content and keep serving paste
  // requests until another client takes ownership.
  bool SetText(const std::string& text);

 private:
  KeyboardTextSelection() = default;
  bool EnsureStartedLocked();
  void Run();
  void HandleRequest(void* request);

  std::mutex set_mutex_;
  std::mutex text_mutex_;
  std::string text_;
  std::thread thread_;
  bool started_ = false;
  void* display_ = nullptr;      // Display*, owned by the event thread use.
  unsigned long window_ = 0;     // Window
  unsigned long owner_time_ = 0; // Time of clipboard acquisition
  unsigned long atom_clipboard_ = 0;
  unsigned long atom_utf8_ = 0;
  unsigned long atom_text_ = 0;
  unsigned long atom_string_ = 0;
  unsigned long atom_targets_ = 0;
  unsigned long atom_timestamp_ = 0;
};

}  // namespace crossdesk

#endif  // _KEYBOARD_TEXT_SELECTION_H_
