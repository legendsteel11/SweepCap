#pragma once

#include <windows.h>
#include <shellapi.h>
#include <wil/resource.h>

namespace sc {

// Owns a single tray icon.
//
// Shell_NotifyIcon loses the icon when Explorer restarts. The owner window has
// to receive the "TaskbarCreated" broadcast and call Restore().
class Tray {
public:
    Tray() = default;
    ~Tray();

    Tray(const Tray&) = delete;
    Tray& operator=(const Tray&) = delete;

    // owner must be a top-level window. Message-only windows (HWND_MESSAGE) do
    // not receive broadcasts such as TaskbarCreated.
    bool Add(HWND owner, UINT callbackMessage, UINT iconId);
    bool Restore();
    void Remove();

    // Balloon over the tray icon. Used only to report that a capture could not
    // be delivered, or that its file was diverted to the default folder, both
    // rare enough that it never becomes noise.
    //
    // Windows can suppress this: notifications turned off for the application,
    // or focus assist. There is no reliable way to tell that it was swallowed,
    // and the alternative of a message box would steal focus from whatever the
    // capture was taken of.
    bool ShowBalloon(const wchar_t* title, const wchar_t* text);

    UINT IconId() const { return iconId_; }

private:
    bool Register();

    HWND owner_ = nullptr;
    UINT callbackMessage_ = 0;
    UINT iconId_ = 0;
    wil::unique_hicon icon_;
    bool added_ = false;
};

// Removes the tray settings Windows keeps for SweepCap copies at other paths.
//
// Windows 11 remembers every notification icon per executable path, under
// HKCU\Control Panel\NotifyIconSettings, and never forgets one. The icon is
// registered by number rather than GUID, so the path is its identity: every
// folder a copy has run from leaves another "SweepCap" row in Settings >
// Taskbar > Other system tray icons. A GUID would not help, since Windows
// ties a GUID to the first path that used it and refuses it from anywhere
// else, which breaks a portable executable the moment it is moved.
//
// Run at every start, this leaves the running copy as the only row. A copy
// removed here gets a fresh row from Windows when it runs again; what it loses
// is whether that row was set to show on the taskbar.
//
// Narrow on purpose: only file names of the form SweepCap.exe,
// SweepCap-<suffix>.exe or SweepCap (n).exe, and never the running copy,
// whether its row names it by the path it was started from or by another
// path to the same file. A stored path that cannot be resolved is left alone,
// since it might be the running copy written in another form.
//
// Telling one file from another means opening it, and a path on a network
// share that has gone away can take many seconds to fail, so this belongs on
// a worker thread.
//
// Windows 10 keeps this list elsewhere, in a binary value that cannot be
// edited while Explorer runs; there the key is absent and nothing happens.
// Explorer also holds the list in memory, so a removed row may stay visible
// in Settings until Explorer restarts.
//
// Returns the number of rows removed.
int RemoveStaleTrayEntries();

}  // namespace sc
