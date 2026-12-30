#pragma once
// ─── Dice!Next — tray icon on Linux and macOS desktops ───────────
// The icon belongs to a helper process: this program started with --tray-icon.
// A toolkit wants the main thread for itself, and a fault in it must not take
// the core down. Over the helper's standard input and output go lines of text:
//   core → helper   text <tooltip>
//   helper → core   shown | hidden | quit
// The helper ends with the core, whose end closes the connection.

#include <cstdint>
#include <functional>
#include <string>

namespace dice {

inline constexpr char kTrayHelperArgument[] = "--tray-icon";

/// Runs the helper: --tray-icon <port> <application folder>.
int runTrayHelper(int argc, char* argv[]);

/// Shows the icon if this is a desktop with a tray. While it is shown, closing
/// the terminal window leaves the core running in the tray.
/// @p onExit is called when the user picks 退出.
void startSystemTray(uint16_t port, std::function<void()> onExit, bool startHidden = false, const std::string& text = "");
void updateSystemTrayText(const std::string& text);
/// Whether the icon is shown at the moment.
bool systemTrayShown();

namespace tray_detail {
inline constexpr char kOpenFolder[] = "打开应用目录";
inline constexpr char kOpenWeb[] = "打开网页面板";
inline constexpr char kQuit[] = "退出";

/// The icon and its menu, in tray_linux.cpp and tray_mac.mm. Returns when the
/// core has gone, or at once where no icon can be shown.
int runTrayIcon(uint16_t port, const std::string& folder);

/// Splits what arrives on standard input into tooltips. False at its end.
bool readTooltip(std::string& tooltip, bool& changed);
/// Tells the core something.
void tellCore(const char* line);
}  // namespace tray_detail

}  // namespace dice
