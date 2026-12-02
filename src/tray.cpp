#include "tray.h"

#include <commctrl.h>
#include <shlobj.h>
// Again, now that the COM headers are in: this enables the CoTaskMem wrappers.
#include <wil/resource.h>

#include <string>
#include <string_view>
#include <vector>

#include "../res/resource.h"
#include "app_name.h"
#include "log.h"

namespace sc {
namespace {

constexpr wchar_t kNotifyIconSettingsKey[] = L"Control Panel\\NotifyIconSettings";

bool EqualsIgnoreCase(std::wstring_view a, std::wstring_view b) {
    return CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(),
                                static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

bool IsAsciiAlnum(wchar_t c) {
    return (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z');
}

// SweepCap.exe, SweepCap-1.2.0.exe, SweepCap (1).exe. The last is what a
// browser names a second download of the same file, which is how an update
// arrives from the download button.
//
// Anything after the name has to be set off from it, so an executable that
// merely starts with the same letters is never taken for this one.
bool IsOurExecutableName(std::wstring_view name) {
    constexpr std::wstring_view stem = SWEEPCAP_NAME_W;
    constexpr std::wstring_view extension = L".exe";
    if (name.size() < stem.size() + extension.size() ||
        !EqualsIgnoreCase(name.substr(0, stem.size()), stem) ||
        !EqualsIgnoreCase(name.substr(name.size() - extension.size()), extension)) {
        return false;
    }
    const std::wstring_view middle =
        name.substr(stem.size(), name.size() - stem.size() - extension.size());
    if (middle.empty()) {
        return true;
    }
    if (middle.front() != L'-' && middle.front() != L'_' && middle.front() != L' ') {
        return false;
    }
    for (const wchar_t c : middle) {
        if (!IsAsciiAlnum(c) && c != L'-' && c != L'_' && c != L'.' && c != L' ' && c != L'(' &&
            c != L')') {
            return false;
        }
    }
    return true;
}

bool FullPath(const std::wstring& path, std::wstring& out) {
    const DWORD needed = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
    if (needed == 0) {
        return false;
    }
    out.resize(needed);
    const DWORD written = GetFullPathNameW(path.c_str(), needed, out.data(), nullptr);
    if (written == 0 || written >= needed) {
        return false;
    }
    out.resize(written);
    return true;
}

// Which file a path names, independent of how the path is spelled: the volume
// and the file's index on it. Two spellings of one file (a subst drive, a
// mapped network drive, a symbolic link) give the same identity.
struct FileIdentity {
    DWORD volume = 0;
    DWORD indexHigh = 0;
    DWORD indexLow = 0;

    bool operator==(const FileIdentity&) const = default;
};

// Asks for attributes only and shares everything, so a copy that is running
// or being replaced can still be looked at.
bool IdentityOf(const std::wstring& path, FileIdentity& out) {
    wil::unique_hfile file{CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                       nullptr, OPEN_EXISTING, 0, nullptr)};
    if (!file) {
        return false;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(file.get(), &info)) {
        return false;
    }
    out = FileIdentity{info.dwVolumeSerialNumber, info.nFileIndexHigh, info.nFileIndexLow};
    return true;
}

// Explorer writes some paths with a known folder ID in place of the folder:
// {6D809377-...}\SweepCap\SweepCap.exe is under Program Files.
bool ResolveStoredPath(const std::wstring& stored, std::wstring& out) {
    if (stored.empty() || stored.front() != L'{') {
        return FullPath(stored, out);
    }
    const size_t close = stored.find(L'}');
    if (close == std::wstring::npos) {
        return false;
    }
    GUID folder{};
    if (FAILED(IIDFromString(stored.substr(0, close + 1).c_str(), &folder))) {
        return false;
    }
    wil::unique_cotaskmem_string base;
    if (FAILED(SHGetKnownFolderPath(folder, 0, nullptr, &base)) || !base) {
        return false;
    }
    std::wstring rest = stored.substr(close + 1);
    while (!rest.empty() && rest.front() == L'\\') {
        rest.erase(0, 1);
    }
    return FullPath(std::wstring(base.get()) + L"\\" + rest, out);
}

// Small icon for the tray. LoadIconMetric picks a size appropriate for the
// current DPI. It needs comctl32 v6, which the manifest declares.
wil::unique_hicon LoadTrayIcon() {
    HICON raw = nullptr;
    const HRESULT hr = LoadIconMetric(GetModuleHandleW(nullptr),
                                      MAKEINTRESOURCEW(IDI_APPICON), LIM_SMALL, &raw);
    if (FAILED(hr)) {
        SC_LOG(L"LoadIconMetric failed hr=0x%08lX", static_cast<unsigned long>(hr));
        return {};
    }
    return wil::unique_hicon{raw};
}

void LoadTip(wchar_t* buffer, size_t count) {
    if (LoadStringW(GetModuleHandleW(nullptr), IDS_TRAY_TIP, buffer,
                    static_cast<int>(count)) == 0) {
        wcscpy_s(buffer, count, SWEEPCAP_NAME_W);
    }
}

}  // namespace

Tray::~Tray() { Remove(); }

bool Tray::Add(HWND owner, UINT callbackMessage, UINT iconId) {
    owner_ = owner;
    callbackMessage_ = callbackMessage;
    iconId_ = iconId;
    icon_ = LoadTrayIcon();
    return Register();
}

bool Tray::Register() {
    if (!owner_) {
        return false;
    }

    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = owner_;
    nid.uID = iconId_;
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP;
    nid.uCallbackMessage = callbackMessage_;
    nid.hIcon = icon_.get();
    LoadTip(nid.szTip, ARRAYSIZE(nid.szTip));

    if (!Shell_NotifyIconW(NIM_ADD, &nid)) {
        SC_LOG(L"Shell_NotifyIcon(NIM_ADD) failed err=%lu", GetLastError());
        added_ = false;
        return false;
    }

    // Version 4 delivers mouse position in wParam as screen coordinates and
    // normalises right-click to WM_CONTEXTMENU.
    nid.uVersion = NOTIFYICON_VERSION_4;
    if (!Shell_NotifyIconW(NIM_SETVERSION, &nid)) {
        SC_LOG(L"Shell_NotifyIcon(NIM_SETVERSION) failed err=%lu", GetLastError());
    }

    added_ = true;
    return true;
}

bool Tray::Restore() {
    // After an Explorer restart the previous registration is already gone, so
    // add a fresh one instead of trying to delete first.
    added_ = false;
    const bool ok = Register();
    SC_LOG(L"TaskbarCreated: tray icon re-registration %s", ok ? L"succeeded" : L"failed");
    return ok;
}

bool Tray::ShowBalloon(const wchar_t* title, const wchar_t* text) {
    if (!added_ || title == nullptr || text == nullptr) {
        return false;
    }

    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = owner_;
    nid.uID = iconId_;
    nid.uFlags = NIF_INFO;
    // NIIF_WARNING draws the system warning glyph. NIIF_NOSOUND is deliberately
    // not set: this only appears when a capture was lost, which is worth a
    // sound.
    nid.dwInfoFlags = NIIF_WARNING;
    wcscpy_s(nid.szInfoTitle, ARRAYSIZE(nid.szInfoTitle), title);
    wcscpy_s(nid.szInfo, ARRAYSIZE(nid.szInfo), text);

    if (!Shell_NotifyIconW(NIM_MODIFY, &nid)) {
        SC_LOG(L"Shell_NotifyIcon(NIF_INFO) failed err=%lu", GetLastError());
        return false;
    }
    return true;
}

void Tray::Remove() {
    if (!added_) {
        return;
    }
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = owner_;
    nid.uID = iconId_;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    added_ = false;
}

int RemoveStaleTrayEntries() {
    // A path too long for the buffer comes back cut short, and a cut path
    // would match nothing, so every entry would look stale. Skip instead.
    wchar_t module[MAX_PATH];
    const DWORD length = GetModuleFileNameW(nullptr, module, ARRAYSIZE(module));
    std::wstring current;
    if (length == 0 || length >= ARRAYSIZE(module) || !FullPath(module, current)) {
        return 0;
    }
    // Without its own identity there is no telling another spelling of this
    // file from another copy, and guessing wrong removes the running copy's
    // row. Nothing is removed in that case.
    FileIdentity self;
    if (!IdentityOf(current, self)) {
        SC_LOG(L"[tray] could not identify the running executable; cleanup skipped");
        return 0;
    }

    wil::unique_hkey root;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kNotifyIconSettingsKey, 0, KEY_READ | DELETE, &root) !=
        ERROR_SUCCESS) {
        return 0;  // Windows 10, or no icon remembered yet
    }

    // Collected first and removed afterwards: deleting while enumerating by
    // index shifts the indices and skips entries.
    std::vector<std::wstring> stale;
    for (DWORD index = 0;; ++index) {
        wchar_t name[256];
        DWORD nameLength = ARRAYSIZE(name);
        const LSTATUS status = RegEnumKeyExW(root.get(), index, name, &nameLength, nullptr,
                                             nullptr, nullptr, nullptr);
        if (status == ERROR_NO_MORE_ITEMS) {
            break;
        }
        if (status != ERROR_SUCCESS) {
            continue;
        }

        wchar_t stored[1024];
        DWORD bytes = sizeof(stored);
        if (RegGetValueW(root.get(), name, L"ExecutablePath", RRF_RT_REG_SZ, nullptr, stored,
                         &bytes) != ERROR_SUCCESS) {
            continue;
        }
        const std::wstring storedPath = stored;
        const size_t slash = storedPath.find_last_of(L'\\');
        const std::wstring_view leaf =
            std::wstring_view(storedPath).substr(slash == std::wstring::npos ? 0 : slash + 1);
        if (!IsOurExecutableName(leaf)) {
            continue;
        }

        std::wstring resolved;
        if (!ResolveStoredPath(storedPath, resolved)) {
            SC_LOG(L"[tray] left alone, path not resolved: %s", storedPath.c_str());
            continue;
        }
        if (EqualsIgnoreCase(resolved, current)) {
            continue;
        }
        // The path Explorer recorded need not be spelled the way this process
        // was started: a subst drive, a mapped network drive or a symbolic
        // link gives one file two paths. Taking that for another copy would
        // remove the running copy's row on every start.
        FileIdentity other;
        if (IdentityOf(resolved, other) && other == self) {
            SC_LOG(L"[tray] same file under another path, kept: %s", resolved.c_str());
            continue;
        }
        SC_LOG(L"[tray] stale tray entry: %s", resolved.c_str());
        stale.emplace_back(name);
    }

    int removed = 0;
    for (const std::wstring& name : stale) {
        const LSTATUS status = RegDeleteTreeW(root.get(), name.c_str());
        if (status == ERROR_SUCCESS) {
            ++removed;
        } else {
            SC_LOG(L"[tray] could not remove entry %s (%ld)", name.c_str(),
                   static_cast<long>(status));
        }
    }
    if (removed > 0) {
        SC_LOG(L"[tray] removed %d stale tray entr%s", removed, removed == 1 ? L"y" : L"ies");
    }
    return removed;
}

}  // namespace sc
