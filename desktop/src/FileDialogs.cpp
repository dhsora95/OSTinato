#include "FileDialogs.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shobjidl.h>
#endif

namespace vgmb::ui {

#ifdef _WIN32
namespace {

// Converts a UTF-8 std::string into a UTF-16 std::wstring for Win32 APIs.
std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

// Shows a Windows COM file or folder picker dialog and returns the chosen path.
std::optional<std::filesystem::path> runWin32OpenDialog(
    const char* title,
    bool pickFolder,
    const std::vector<FileDialogFilter>& filters) {
    // Initialize COM on the current thread so the modern Windows file dialog can be created.
    HRESULT hrInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    bool shouldUninit = SUCCEEDED(hrInit);

    IFileOpenDialog* dlg = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&dlg));
    if (FAILED(hr) || !dlg) {
        if (shouldUninit) CoUninitialize();
        return std::nullopt;
    }

    // Configure dialog options (file vs. folder) and optional title text.
    DWORD opts = 0;
    if (SUCCEEDED(dlg->GetOptions(&opts))) {
        opts |= FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST;
        if (pickFolder) {
            opts |= FOS_PICKFOLDERS;
        } else {
            opts |= FOS_FILEMUSTEXIST;
        }
        dlg->SetOptions(opts);
    }

    if (title && title[0] != '\0') {
        std::wstring wTitle = utf8ToWide(title);
        dlg->SetTitle(wTitle.c_str());
    }

    // Register file-type filter specs when picking a file instead of a folder.
    std::vector<std::wstring> wLabels;
    std::vector<std::wstring> wPatterns;
    std::vector<COMDLG_FILTERSPEC> specs;
    if (!pickFolder && !filters.empty()) {
        wLabels.reserve(filters.size());
        wPatterns.reserve(filters.size());
        specs.reserve(filters.size());
        for (const auto& f : filters) {
            wLabels.push_back(utf8ToWide(f.label));
            wPatterns.push_back(utf8ToWide(f.pattern));
            specs.push_back(COMDLG_FILTERSPEC{wLabels.back().c_str(), wPatterns.back().c_str()});
        }
        dlg->SetFileTypes(static_cast<UINT>(specs.size()), specs.data());
        dlg->SetFileTypeIndex(1);
    }

    // Show the dialog, read back the chosen filesystem path, and release COM objects.
    std::optional<std::filesystem::path> result;
    if (SUCCEEDED(dlg->Show(nullptr))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dlg->GetResult(&item)) && item) {
            PWSTR pszFilePath = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &pszFilePath)) && pszFilePath) {
                result = std::filesystem::path(pszFilePath);
                CoTaskMemFree(pszFilePath);
            }
            item->Release();
        }
    }

    dlg->Release();
    if (shouldUninit) CoUninitialize();
    return result;
}

} // namespace
#endif

// Opens a native file-selection dialog (currently implemented on Windows).
std::optional<std::filesystem::path> PickOpenFileDialog(
    const char* title,
    const std::vector<FileDialogFilter>& filters) {
#ifdef _WIN32
    return runWin32OpenDialog(title, false, filters);
#else
    (void)title;
    (void)filters;
    return std::nullopt;
#endif
}

// Opens a native folder-selection dialog (currently implemented on Windows).
std::optional<std::filesystem::path> PickFolderDialog(const char* title) {
#ifdef _WIN32
    return runWin32OpenDialog(title, true, {});
#else
    (void)title;
    return std::nullopt;
#endif
}

} // namespace vgmb::ui
