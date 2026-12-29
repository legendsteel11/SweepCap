#include "session.h"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <string>
#include <vector>

#include "config.h"
#include "grid.h"
#include "hook.h"
#include "log.h"
#include "output.h"
#include "settings.h"
#include "windowpick.h"

namespace sc {
namespace {

// A pre-grabbed frame older than this is discarded and taken again. The
// modifier watch refreshes every 1.5 s, so a normal flow never reaches it.
constexpr ULONGLONG kPrewarmMaxAgeMs = 3000;

// Handoff slot between the worker thread and the UI thread.
std::mutex g_prewarmMutex;
std::unique_ptr<FrozenFrame> g_prewarmed;
volatile LONG g_prewarmBusy = 0;
PTP_WORK g_prewarmWork = nullptr;

// Elapsed-time helper for instrumentation.
class Stopwatch {
public:
    Stopwatch() {
        QueryPerformanceFrequency(&freq_);
        QueryPerformanceCounter(&start_);
    }
    double ElapsedMs() const {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        return static_cast<double>(now.QuadPart - start_.QuadPart) * 1000.0 /
               static_cast<double>(freq_.QuadPart);
    }

private:
    LARGE_INTEGER freq_{};
    LARGE_INTEGER start_{};
};

RECT MakeRect(POINT a, POINT b) {
    return RECT{std::min(a.x, b.x), std::min(a.y, b.y), std::max(a.x, b.x), std::max(a.y, b.y)};
}

// Pushes a collapsed pair of grid lines apart by one cell.
//
// The drag direction decides which side moves, but at the very edge of the
// screen that direction points off it, and a selection that lies entirely
// outside the frozen frame cannot be cropped at all: the capture then fails
// with nothing to show for it. A drag started on the last pixel of a screen is
// exactly how that happens. When the preferred side would leave the frame, the
// other one moves instead.
void GrowOneCell(const GridAxis& axis, long long& low, long long& high, bool towardLow,
                 LONG min, LONG max) {
    if (low != high) {
        return;
    }
    const bool lowFits = axis.Line(low - 1) >= min;
    const bool highFits = axis.Line(high + 1) <= max;
    if (towardLow ? lowFits : highFits) {
        towardLow ? --low : ++high;
    } else if (lowFits) {
        --low;
    } else {
        ++high;
    }
}

// The grid cell a point falls in.
RECT CellAt(POINT pt, const RECT& area, const settings::GridChoice& grid) {
    const GridAxis x = HorizontalAxis(area, grid);
    const GridAxis y = VerticalAxis(area, grid);
    const long long cx = x.IndexBelow(pt.x);
    const long long cy = y.IndexBelow(pt.y);
    return RECT{x.Line(cx), y.Line(cy), x.Line(cx + 1), y.Line(cy + 1)};
}

// The monitor a point sits on. The grid is anchored to this rather than to the
// virtual desktop, because monitors can start at offsets that are not multiples
// of the pitch, and because a division count means nothing without knowing
// which screen it divides.
//
// rcMonitor, not rcWork: a capture may well want the taskbar in it.
RECT MonitorAreaFor(POINT pt) {
    HMONITOR monitor = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (monitor != nullptr && GetMonitorInfoW(monitor, &info)) {
        return info.rcMonitor;
    }
    return RECT{0, 0, 1920, 1080};
}

void CALLBACK PrewarmWork(PTP_CALLBACK_INSTANCE, PVOID, PTP_WORK) {
    auto frame = std::make_unique<FrozenFrame>();
    const bool ok = frame->GrabPixels();
    {
        std::lock_guard lock(g_prewarmMutex);
        g_prewarmed = ok ? std::move(frame) : nullptr;
    }
    InterlockedExchange(&g_prewarmBusy, 0);
}

// Takes the pre-grabbed frame if it is still fresh, leaving the slot empty.
std::unique_ptr<FrozenFrame> TakeFreshPrewarm(ULONGLONG* outAgeMs) {
    std::lock_guard lock(g_prewarmMutex);
    if (!g_prewarmed) {
        return nullptr;
    }
    const ULONGLONG age = GetTickCount64() - g_prewarmed->GrabbedAt();
    if (age > kPrewarmMaxAgeMs) {
        g_prewarmed.reset();
        return nullptr;
    }
    if (outAgeMs != nullptr) {
        *outAgeMs = age;
    }
    return std::move(g_prewarmed);
}

}  // namespace

void CaptureSession::Init(HWND host) {
    host_ = host;
    g_prewarmWork = CreateThreadpoolWork(PrewarmWork, nullptr, nullptr);
    if (g_prewarmWork == nullptr) {
        SC_LOG(L"[session] CreateThreadpoolWork failed err=%lu; continuing without prewarm.",
               GetLastError());
    }
}

void CaptureSession::Shutdown() {
    if (g_prewarmWork != nullptr) {
        // Wait for the worker before tearing anything down, otherwise shutdown
        // can touch a slot that is already gone.
        WaitForThreadpoolWorkCallbacks(g_prewarmWork, TRUE);
        CloseThreadpoolWork(g_prewarmWork);
        g_prewarmWork = nullptr;
    }
    std::lock_guard lock(g_prewarmMutex);
    g_prewarmed.reset();
}

void CaptureSession::Prewarm() {
    if (active_ || armed_ || g_prewarmWork == nullptr) {
        return;
    }
    // Create the overlay window ahead of the click as well.
    overlay_.Prepare();

    // Do not stack requests while one is already running.
    if (InterlockedCompareExchange(&g_prewarmBusy, 1, 0) != 0) {
        return;
    }
    SubmitThreadpoolWork(g_prewarmWork);
}

void CaptureSession::DropPrewarm() {
    // The modifier was released; there is no reason to keep tens of megabytes
    // of screen data resident.
    std::lock_guard lock(g_prewarmMutex);
    g_prewarmed.reset();
}

bool CaptureSession::WindowLatched() const { return hasPick_ && !pickReleased_; }

bool CaptureSession::WindowShown() const {
    return WindowLatched() &&
           GetTickCount64() - dragStartedAt_ >= kWindowHighlightDelayMs;
}

bool CaptureSession::DragStarted() const {
    const POINT anchor = hook::Anchor();
    const POINT current = hook::Current();
    const double dx = static_cast<double>(current.x - anchor.x);
    const double dy = static_cast<double>(current.y - anchor.y);
    return std::sqrt(dx * dx + dy * dy) >= config::kMinDragPixels;
}

bool CaptureSession::SelectionDecided() const { return DragStarted() || WindowShown(); }

void CaptureSession::ShowOverlay(const RECT& selection, bool windowMode) {
    if (overlayShown_ || !frame_) {
        return;
    }
    overlayShown_ = true;
    const Stopwatch watch;
    if (!overlay_.Show(*frame_, hook::Anchor(), selection, windowMode, hook::Current())) {
        SC_LOG(L"[session] overlay failed to show; carrying on without it.");
        return;
    }
    SC_LOG(L"[session] overlay up in %.2f ms", watch.ElapsedMs());
}

void CaptureSession::UpdatePickRelease() {
    if (!hasPick_ || pickReleased_) {
        return;
    }
    const POINT anchor = hook::Anchor();
    const POINT current = hook::Current();
    const double dx = static_cast<double>(current.x - anchor.x);
    const double dy = static_cast<double>(current.y - anchor.y);
    // Once this is a drag it stays a drag; coming back inside the threshold
    // must not resurrect the window, or a careful small selection would turn
    // into a whole window on release.
    if (std::sqrt(dx * dx + dy * dy) >= config::kMinDragPixels) {
        pickReleased_ = true;
    }
}

RECT CaptureSession::CurrentSelection() const {
    return WindowShown() ? pick_.frame : RawOrSnapped();
}

RECT CaptureSession::RawOrSnapped() const {
    const RECT raw = MakeRect(hook::Anchor(), hook::Current());
    if (!snapEnabled_) {
        return raw;
    }

    const settings::GridChoice& grid = settings::Grid();
    const GridAxis x = HorizontalAxis(gridArea_, grid);
    const GridAxis y = VerticalAxis(gridArea_, grid);

    long long left = x.NearestIndex(raw.left);
    long long right = x.NearestIndex(raw.right);
    long long top = y.NearestIndex(raw.top);
    long long bottom = y.NearestIndex(raw.bottom);

    // Rounding both edges to the nearest line can collapse a short drag to
    // nothing. Keep at least one cell, growing in the direction of the drag.
    // Working in line numbers rather than pixels matters for division grids,
    // where neighbouring lines are not always the same distance apart.
    const RECT limit = frame_ ? frame_->Bounds() : RECT{LONG_MIN, LONG_MIN, LONG_MAX, LONG_MAX};
    GrowOneCell(x, left, right, hook::Current().x < hook::Anchor().x, limit.left, limit.right);
    GrowOneCell(y, top, bottom, hook::Current().y < hook::Anchor().y, limit.top, limit.bottom);

    return RECT{x.Line(left), y.Line(top), x.Line(right), y.Line(bottom)};
}

void CaptureSession::Tick() {
    if (!active_) {
        return;
    }
    UpdatePickRelease();
    const bool held = settings::SnapModifierHeld();
    const bool shown = WindowShown();
    if (held == snapEnabled_ && shown == windowShownLast_) {
        return;
    }
    snapEnabled_ = held;
    windowShownLast_ = shown;
    if (!SelectionDecided()) {
        return;
    }
    ShowOverlay(CurrentSelection(), shown);
    overlay_.SetSelection(CurrentSelection(), shown, hook::Current());
}

void CaptureSession::EndFlash() {
    if (!flashing_) {
        return;
    }
    flashing_ = false;
    if (owner_ != nullptr) {
        KillTimer(owner_, kFlashTimerId);
    }
    Teardown();
}

bool CaptureSession::Arm(HWND owner) {
    if (active_ || armed_) {
        return false;
    }
    EndFlash();
    owner_ = owner;

    // Grabbed here on the UI thread, which holds up the mouse for the length
    // of the read. There is no gesture in flight to stall, only a menu click
    // that has just finished, and the pre-grab worker has no way to hand a
    // frame back at a given moment.
    const Stopwatch watch;
    frame_ = std::make_unique<FrozenFrame>();
    if (!frame_->Grab()) {
        SC_LOG(L"[session] menu capture: freeze frame failed");
        frame_.reset();
        return false;
    }
    const double grabMs = watch.ElapsedMs();

    // An empty selection paints the whole screen as outside it, dimmed, which
    // is the sign that a capture is waiting.
    POINT cursor{};
    GetCursorPos(&cursor);
    const RECT empty{cursor.x, cursor.y, cursor.x, cursor.y};
    if (!overlay_.Show(*frame_, cursor, empty, false, cursor)) {
        SC_LOG(L"[session] menu capture: overlay failed to show");
        frame_.reset();
        return false;
    }
    overlayShown_ = true;
    armed_ = true;
    hook::Arm();
    // Escape is polled on this timer, and it has to work before the click too.
    SetTimer(owner_, kEscapeTimerId, kEscapeTimerMs, nullptr);
    SC_LOG(L"[session] menu capture armed: grab %.2f ms, overlay up %.2f ms", grabMs,
           watch.ElapsedMs());
    return true;
}

void CaptureSession::Begin(HWND owner) {
    // Armed from the tray menu: the frame is grabbed and the overlay is up
    // already, and both carry into the session.
    const bool fromMenu = armed_;
    armed_ = false;

    // A border still showing from the previous capture goes now rather than
    // outliving the drag that is starting.
    EndFlash();
    if (active_) {
        SC_LOG(L"[session] Begin while already active; dropping the previous session.");
        Teardown();
    }

    owner_ = owner;
    const POINT anchor = hook::Anchor();
    const Stopwatch watch;

    ULONGLONG age = 0;
    if (!fromMenu) {
        frame_ = TakeFreshPrewarm(&age);
    }
    if (fromMenu && frame_) {
        SC_LOG(L"[session] start anchor=(%ld,%ld) from the menu capture", anchor.x, anchor.y);
    } else if (frame_) {
        SC_LOG(L"[session] start anchor=(%ld,%ld) using prewarmed frame (%llu ms old)",
               anchor.x, anchor.y, age);
    } else {
        SC_LOG(L"[session] start anchor=(%ld,%ld) no prewarmed frame; grabbing now", anchor.x,
               anchor.y);
        frame_ = std::make_unique<FrozenFrame>();
        if (!frame_->GrabPixels()) {
            SC_LOG(L"[session] freeze frame failed; aborting.");
            hook::CancelDrag();
            Teardown();
            return;
        }
    }

    snapEnabled_ = settings::SnapModifierHeld();
    gridArea_ = MonitorAreaFor(anchor);
    startCell_ = CellAt(anchor, gridArea_, settings::Grid());

    // Find what a release would capture. Three rules in order: the window under
    // the cursor, then a window with an exposed corner in the starting cell,
    // then the whole monitor. The corner rule has to come before the monitor
    // one, otherwise bare desktop would always mean full screen and the case it
    // exists for - a window buried except for one corner - would never fire.
    //
    // All of this has to run before the overlay goes up. The exposure test asks
    // WindowFromPoint what owns a pixel, and once the overlay covers the screen
    // the answer is always the overlay. A capture started from the menu has the
    // overlay up already, so it is made transparent to hit testing for the
    // length of the lookup.
    hasPick_ = false;
    pickReleased_ = false;
    pick_ = WindowPick{};
    if (fromMenu) {
        overlay_.SetHitTestTransparent(true);
    }
    {
        const Stopwatch pickWatch;
        const wchar_t* rule = L"window under cursor";
        hasPick_ = PickWindowAt(anchor, &pick_);
        if (!hasPick_ && snapEnabled_) {
            rule = L"corner in start cell";
            hasPick_ = PickWindowByCorner(startCell_, &pick_);
        }
        if (!hasPick_) {
            rule = L"whole monitor";
            hasPick_ = PickMonitorAt(anchor, &pick_);
        }
        pickRule_ = hasPick_ ? rule : nullptr;
        // Named here rather than at the end of the drag: the window may be
        // gone by then, and this is the same place that already has to run
        // before the overlay covers the screen. A free drag keeps the name of
        // the window it started over.
        appName_ = AppNameForWindow(pick_.hwnd);
        if (hasPick_) {
            SC_LOG(L"[session] pick (%s, %.2f ms) %ldx%ld corner radius %d", rule,
                   pickWatch.ElapsedMs(), pick_.frame.right - pick_.frame.left,
                   pick_.frame.bottom - pick_.frame.top, pick_.cornerRadius);
        }
    }
    if (fromMenu) {
        overlay_.SetHitTestTransparent(false);
    }

    // The DC is attached now rather than with the overlay: it is cheap, it is
    // the last thing that can fail, and failing here still leaves the press
    // recoverable. The overlay itself waits for the selection to be decided.
    if (!frame_->AttachDc()) {
        SC_LOG(L"[session] frame DC failed; aborting.");
        hook::CancelDrag();
        Teardown();
        return;
    }

    dragStartedAt_ = GetTickCount64();
    windowShownLast_ = false;
    // From the menu the overlay is up already, dimming the whole screen, and
    // stays that way until the selection is decided.
    overlayShown_ = fromMenu;

    active_ = true;
    SetTimer(owner_, kEscapeTimerId, kEscapeTimerMs, nullptr);
    SC_LOG(L"[session] ready in %.2f ms", watch.ElapsedMs());
}

void CaptureSession::Update() {
    hook::AcknowledgeUpdate();
    if (!active_) {
        return;
    }
    UpdatePickRelease();
    snapEnabled_ = settings::SnapModifierHeld();
    windowShownLast_ = WindowShown();
    if (!SelectionDecided()) {
        return;
    }
    ShowOverlay(CurrentSelection(), windowShownLast_);
    overlay_.SetSelection(CurrentSelection(), windowShownLast_, hook::Current());
}

CaptureResult CaptureSession::Finish(HWND owner) {
    if (!active_) {
        return {};
    }

    UpdatePickRelease();
    const bool windowPick = WindowLatched();
    // Uses the pick even when the highlight never had time to appear, so a
    // quick click still captures the window.
    const RECT selection = windowPick ? pick_.frame : RawOrSnapped();
    const POINT anchor = hook::Anchor();
    const POINT current = hook::Current();
    const double dx = static_cast<double>(current.x - anchor.x);
    const double dy = static_cast<double>(current.y - anchor.y);
    const double distance = std::sqrt(dx * dx + dy * dy);

    // A click that takes a whole window finishes before the highlight was ever
    // due, so nothing was drawn and there is no sign it happened. Paint the
    // border now and hold it briefly instead of clearing straight away.
    //
    // A drag needs none of this: its rectangle was on screen the whole time.
    const bool flash = windowPick && !WindowShown();
    if (flash) {
        ShowOverlay(pick_.frame, true);
        overlay_.SetSelection(pick_.frame, true, hook::Current());
    } else {
        // Take the overlay down first. Cropping reads the frozen frame either
        // way, but clearing the screen sooner is what makes it feel immediate.
        overlay_.Hide();
    }

    // A whole-window pick is deliberate even without any movement, so the
    // accidental-trigger threshold does not apply to it.
    if (!windowPick && distance < config::kMinDragPixels) {
        SC_LOG(L"[session] drag was only %.0fpx (minimum %d); cancelling.", distance,
               config::kMinDragPixels);
        Teardown();
        return {};
    }

    const Stopwatch cropWatch;
    Bitmap32 shot = frame_->Crop(selection);
    if (windowPick) {
        // Windows 11 rounds window corners, so a straight rectangular crop
        // brings the background along in all four of them.
        CarveRoundedCorners(shot, pick_.cornerRadius);
    }
    if (!shot.Valid()) {
        SC_LOG(L"[session] crop failed rect=(%ld,%ld,%ld,%ld)", selection.left, selection.top,
               selection.right, selection.bottom);
        if (host_ != nullptr) {
            PostMessageW(host_, WM_SC_DELIVERY_FAILED, kDeliveryCaptureFailed, 0);
        }
        Teardown();
        return {};
    }
    const double cropMs = cropWatch.ElapsedMs();

    const Stopwatch encodeWatch;
    const std::vector<uint8_t> png = EncodePng(shot);
    const double encodeMs = encodeWatch.ElapsedMs();

    // Saved before the clipboard is filled: the clipboard carries the file as
    // well as the pixels, and the file has to exist by then. Both take well
    // under a millisecond, so the order costs the clipboard nothing.
    double saveMs = 0.0;
    SaveResult saveResult = SaveResult::kFailed;
    std::wstring path;
    if (config::kSaveToFile) {
        const Stopwatch watch;
        saveResult = SavePng(png, appName_, path);
        saveMs = watch.ElapsedMs();
    }
    const bool saveOk = saveResult != SaveResult::kFailed;

    double clipboardMs = 0.0;
    bool clipboardOk = false;
    if (config::kCopyToClipboard) {
        const Stopwatch watch;
        clipboardOk = CopyToClipboard(owner, shot, png, saveOk ? path : std::wstring{});
        clipboardMs = watch.ElapsedMs();
    }

    // The rectangle is logged, not just its size, because a snapped selection
    // only proves the grid origin through where its edges landed. On a monitor
    // that starts at an offset which is not a multiple of the pitch, an origin
    // taken from the virtual desktop instead of the monitor gives the right
    // size and the wrong position.
    SC_LOG(L"[session] done %dx%d (%s) rect=(%ld,%ld,%ld,%ld)  crop %.2f / encode %.2f / "
           L"clipboard %.2f / save %.2f ms",
           shot.width, shot.height,
           windowPick ? pickRule_ : (snapEnabled_ ? L"grid" : L"free"), selection.left,
           selection.top, selection.right, selection.bottom, cropMs, encodeMs, clipboardMs,
           saveMs);
    SC_LOG(L"[session] PNG %zu bytes, clipboard=%s, save=%s %s", png.size(),
           clipboardOk ? L"ok" : L"failed", saveOk ? L"ok" : L"failed",
           saveOk ? path.c_str() : L"");
    SC_LOG_RESOURCES(L"after capture");

    // Say so when a capture did not arrive anywhere, or arrived somewhere the
    // user did not choose. Release builds compile every SC_LOG away, so
    // without this a failed save is indistinguishable from a successful one:
    // the overlay disappears either way.
    WPARAM failures = 0;
    if (config::kCopyToClipboard && !clipboardOk) {
        failures |= kDeliveryClipboardFailed;
    }
    if (config::kSaveToFile && !saveOk) {
        failures |= kDeliverySaveFailed;
    }
    if (saveResult == SaveResult::kSavedToDefault) {
        failures |= kDeliverySaveFellBack;
    }
    if (png.empty()) {
        failures |= kDeliveryCaptureFailed;
    }
    if (failures != 0 && host_ != nullptr) {
        PostMessageW(host_, WM_SC_DELIVERY_FAILED, failures, 0);
    }

    // Delivery is done; the image is not needed here any more.
    CaptureResult result;
    if (saveOk) {
        result.image = std::move(shot);
        result.path = std::move(path);
    }

    if (flash) {
        // As far as input goes the session is over, so nothing tracks the
        // mouse any more; only the teardown is waiting on the timer.
        active_ = false;
        KillTimer(owner_, kEscapeTimerId);
        flashing_ = true;
        SetTimer(owner_, kFlashTimerId, kFlashMs, nullptr);
        return result;
    }

    Teardown();
    return result;
}

void CaptureSession::Cancel(const wchar_t* reason) {
    // A capture that is over but still showing its border: there is nothing to
    // cancel, only a leftover to clear.
    if (flashing_) {
        EndFlash();
        return;
    }
    if (!active_ && !armed_) {
        return;
    }
    SC_LOG(L"[session] cancelled (%s)%s", reason, armed_ ? L" before the click" : L"");
    Teardown();
}

void CaptureSession::Teardown() {
    if (owner_ != nullptr) {
        KillTimer(owner_, kEscapeTimerId);
        KillTimer(owner_, kFlashTimerId);
    }
    flashing_ = false;
    overlay_.Hide();
    overlayShown_ = false;
    frame_.reset();
    hasPick_ = false;
    pickReleased_ = false;
    windowShownLast_ = false;
    pickRule_ = nullptr;
    pick_ = WindowPick{};
    appName_.clear();
    active_ = false;
    if (armed_) {
        armed_ = false;
        hook::Disarm();
    }
}

}  // namespace sc
