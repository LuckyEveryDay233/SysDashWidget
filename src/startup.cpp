#include "startup.hpp"

#include <windows.h>
#include <shlobj.h>
#include <wrl/client.h>

namespace sysdash::startup {
namespace {

constexpr wchar_t kDescription[] = L"SysDashWidget · 登录 Windows 后显示桌面组件";

struct ShellLink {
    Microsoft::WRL::ComPtr<IShellLinkW> link;
    Microsoft::WRL::ComPtr<IPersistFile> file;

    bool Create() {
        return SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(link.GetAddressOf()))) && SUCCEEDED(link.As(&file));
    }
};

std::filesystem::path Executable() {
    wchar_t path[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, path, ARRAYSIZE(path));
    if (!length || length >= ARRAYSIZE(path)) return {};
    return path;
}

} // namespace

std::filesystem::path UserShortcut() {
    wchar_t folder[MAX_PATH]{};
    if (SHGetFolderPathW(nullptr, CSIDL_STARTUP | CSIDL_FLAG_DONT_VERIFY, nullptr,
        SHGFP_TYPE_CURRENT, folder) != S_OK || !folder[0]) return {};
    return std::filesystem::path(folder) / L"SysDashWidget.lnk";
}

State Read(const std::filesystem::path& shortcut) {
    const auto exe = Executable();
    if (shortcut.empty() || exe.empty()) return State::Unavailable;
    const DWORD attributes = GetFileAttributesW(shortcut.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        const DWORD error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND
            ? State::Off : State::Unavailable;
    }
    if (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) return State::Unavailable;

    // Inspect without Resolve: opening settings must never show a shell dialog.
    ShellLink item;
    wchar_t target[MAX_PATH]{}, args[MAX_PATH]{}, description[MAX_PATH]{};
    if (!item.Create() || FAILED(item.file->Load(shortcut.c_str(), STGM_READ)) ||
        item.link->GetPath(target, ARRAYSIZE(target), nullptr, SLGP_RAWPATH) != S_OK ||
        FAILED(item.link->GetArguments(args, ARRAYSIZE(args))) || args[0]) return State::Unavailable;
    if (_wcsicmp(target, exe.c_str()) == 0) return State::On;
    // Only offer to replace a different portable copy if it is our own link.
    if (SUCCEEDED(item.link->GetDescription(description, ARRAYSIZE(description))) &&
        wcscmp(description, kDescription) == 0) return State::OtherCopy;
    return State::Unavailable;
}

bool SetEnabled(const std::filesystem::path& shortcut, bool enabled) {
    const auto before = Read(shortcut);
    if (before == State::Unavailable) return false;
    if (!enabled) {
        return before == State::Off || (before == State::On && DeleteFileW(shortcut.c_str()));
    }
    if (before == State::On) return true;
    const auto exe = Executable();
    std::error_code error;
    std::filesystem::create_directories(shortcut.parent_path(), error);
    ShellLink item;
    if (error || exe.empty() || !item.Create() || FAILED(item.link->SetPath(exe.c_str())) ||
        FAILED(item.link->SetWorkingDirectory(exe.parent_path().c_str())) ||
        FAILED(item.link->SetDescription(kDescription)) ||
        FAILED(item.file->Save(shortcut.c_str(), TRUE))) return false;
    return Read(shortcut) == State::On;
}

} // namespace sysdash::startup
