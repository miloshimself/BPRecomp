#pragma once

#include <string>

namespace bp::launcher {

// Shows a native macOS folder picker asking the user to locate their
// Burnout Paradise: The Ultimate Box PC installation folder.
// Returns the selected POSIX path, or an empty string if canceled.
std::string prompt_for_game_dir();

// Shows a native macOS critical alert dialog before exiting on fatal setup errors.
void show_error_dialog(const std::string& title, const std::string& message);

}  // namespace bp::launcher
