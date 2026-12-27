#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace vgmb::ui {

// Defines a single file-type filter option shown in an open-file dialog.
struct FileDialogFilter {
    std::string label;   // e.g., "Wii U / ZIP Archives"
    std::string pattern; // Semicolon-separated Win32 wildcard pattern, e.g., "*.wux;*.wud;*.zip"
};

// Opens a native file picker dialog and returns the selected path, or std::nullopt if cancelled.
std::optional<std::filesystem::path> PickOpenFileDialog(
    const char* title,
    const std::vector<FileDialogFilter>& filters = {});

// Opens a native folder picker dialog and returns the selected path, or std::nullopt if cancelled.
std::optional<std::filesystem::path> PickFolderDialog(const char* title);

} // namespace vgmb::ui
