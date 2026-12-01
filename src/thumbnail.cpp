#include "thumbnail.h"

#include <dwmapi.h>
#include <shellapi.h>
#include <shellscalingapi.h>
#include <wincodec.h>
#include <wil/com.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "capture.h"
#include "log.h"
#include "output.h"

namespace sc {
namespace {

constexpr wchar_t kThumbnailClass[] = L"SweepCap.Thumbnail";

// Largest the scaled capture may be, in DIP. A capture smaller than this is
// shown at its own size; enlarging it would only blur it.
constexpr int kMaxImageWidthDip = 280;
constexpr int kMaxImageHeightDip = 180;
// Frame around the image. Equal to the small corner radius, so the rounding
// clips the frame and leaves the picture whole.
constexpr int kPaddingDip = 4;
// Smallest side of the card, so a thin sliver of a capture still leaves
// something that can be hit with the mouse.
constexpr int kMinCardDip = 48;
// Gap between the card and the edges of the work area.
constexpr int kMarginDip = 12;

// Card colour, as components: the GDI brush wants a COLORREF and the card
// bitmap wants a BGRA pixel.
constexpr BYTE kCardRed = 40;
constexpr BYTE kCardGreen = 40;
constexpr BYTE kCardBlue = 44;
constexpr COLORREF kCardBack = RGB(kCardRed, kCardGreen, kCardBlue);
constexpr uint32_t kCardPixel = 0xFF000000u | (uint32_t{kCardRed} << 16) |
                                (uint32_t{kCardGreen} << 8) | uint32_t{kCardBlue};

constexpr UINT_PTR kDismissTimerId = 1;
constexpr UINT_PTR kFadeTimerId = 2;
constexpr UINT kShowMs = 3000;
// Once the pointer leaves, the rest of the time is shorter: the user has
// already looked at it.
constexpr UINT kAfterHoverMs = 1500;

// Opacity steps, as with the overlay: only the window's alpha changes and DWM
// does the blending, so nothing is repainted along the way.
constexpr UINT kFadeStepMs = 16;
constexpr int kFadeInSteps = 5;
constexpr BYTE kFadeInStart = 64;
constexpr int kFadeOutSteps = 8;

bool g_classRegistered = false;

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

// Fits width x height inside the box without enlarging it.
SIZE FitInside(int width, int height, int maxWidth, int maxHeight) {
    const double scale = std::min({1.0, static_cast<double>(maxWidth) / width,
                                   static_cast<double>(maxHeight) / height});
    return SIZE{std::max(1L, std::lround(width * scale)),
                std::max(1L, std::lround(height * scale))};
}

// Scales with WIC's Fant filter, which averages over the whole source area.
// Sampling instead of averaging would drop most of the rows of a 4K capture
// on the way down to thumbnail size, and text would break up into dots.
std::vector<uint32_t> ScaleImage(const Bitmap32& image, int width, int height) {
    std::vector<uint32_t> out;
    if (width == image.width && height == image.height) {
        out = image.pixels;
        return out;
    }

    auto factory = wil::CoCreateInstanceNoThrow<IWICImagingFactory>(CLSID_WICImagingFactory);
    if (!factory) {
        SC_LOG(L"[thumbnail] WICImagingFactory creation failed");
        return out;
    }

    // The buffer is copied by WIC; it is only read here.
    auto* pixels = const_cast<BYTE*>(reinterpret_cast<const BYTE*>(image.pixels.data()));
    wil::com_ptr_nothrow<IWICBitmap> source;
    if (FAILED(factory->CreateBitmapFromMemory(
            static_cast<UINT>(image.width), static_cast<UINT>(image.height),
            GUID_WICPixelFormat32bppBGRA, static_cast<UINT>(image.width) * 4,
            static_cast<UINT>(image.ByteSize()), pixels, &source))) {
        SC_LOG(L"[thumbnail] CreateBitmapFromMemory failed");
        return out;
    }

    wil::com_ptr_nothrow<IWICBitmapScaler> scaler;
    if (FAILED(factory->CreateBitmapScaler(&scaler)) ||
        FAILED(scaler->Initialize(source.get(), static_cast<UINT>(width),
                                  static_cast<UINT>(height), WICBitmapInterpolationModeFant))) {
        SC_LOG(L"[thumbnail] scaler setup failed");
        return out;
    }

    out.resize(static_cast<size_t>(width) * static_cast<size_t>(height));
    if (FAILED(scaler->CopyPixels(nullptr, static_cast<UINT>(width) * 4,
                                  static_cast<UINT>(out.size() * sizeof(uint32_t)),
                                  reinterpret_cast<BYTE*>(out.data())))) {
        SC_LOG(L"[thumbnail] scaling failed");
        out.clear();
    }
    return out;
}

// A whole-window capture has transparent rounded corners, so the image is
// blended onto the card colour rather than copied over it. Straight alpha, as
// the capture itself carries.
uint32_t BlendOnto(uint32_t pixel, uint32_t back) {
    const uint32_t alpha = pixel >> 24;
    if (alpha == 255) {
        return pixel;
    }
    if (alpha == 0) {
        return back;
    }
    const uint32_t inverse = 255 - alpha;
    uint32_t out = 0xFF000000u;
    for (int shift = 0; shift <= 16; shift += 8) {
        const uint32_t s = (pixel >> shift) & 0xFFu;
        const uint32_t b = (back >> shift) & 0xFFu;
        out |= ((s * alpha + b * inverse + 127) / 255) << shift;
    }
    return out;
}

// Where the tray is: the taskbar's own monitor, and which edge the taskbar
// sits on. The notification area is at the far end of the taskbar, so the
// card goes in the work area corner on that side.
//
// Not the tray icon's own position. Windows 11 puts new tray icons in the
// overflow by default, and an icon in there has no position on screen.
struct TaskbarPlace {
    HMONITOR monitor = nullptr;
    UINT edge = ABE_BOTTOM;
};

TaskbarPlace FindTaskbar() {
    TaskbarPlace place;
    APPBARDATA bar{};
    bar.cbSize = sizeof(bar);
    if (SHAppBarMessage(ABM_GETTASKBARPOS, &bar) != 0) {
        place.monitor = MonitorFromRect(&bar.rc, MONITOR_DEFAULTTOPRIMARY);
        place.edge = bar.uEdge;
    } else {
        place.monitor = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    }
    return place;
}

POINT CornerFor(const RECT& work, UINT edge, int width, int height, int margin) {
    switch (edge) {
        case ABE_TOP:
            return POINT{work.right - margin - width, work.top + margin};
        case ABE_LEFT:
            return POINT{work.left + margin, work.bottom - margin - height};
        default:  // bottom and right both end in the bottom right corner
            return POINT{work.right - margin - width, work.bottom - margin - height};
    }
}

}  // namespace

Thumbnail::~Thumbnail() {
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
}

LRESULT CALLBACK Thumbnail::WndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    auto* self = reinterpret_cast<Thumbnail*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
        case WM_NCCREATE: {
            const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lparam);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                              reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            break;
        }

        case WM_ERASEBKGND:
            return 1;  // the card covers every pixel

        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hwnd, &ps);
            if (self != nullptr) {
                self->Paint(dc);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }

        // Never activates, so the application the capture came from keeps
        // focus and a paste goes where the user expects. Mouse messages still
        // arrive.
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;

        case WM_MOUSEMOVE:
            if (self != nullptr) {
                self->OnMouseMove();
            }
            return 0;

        case WM_MOUSELEAVE:
            if (self != nullptr) {
                self->OnMouseLeave();
            }
            return 0;

        case WM_LBUTTONUP:
            if (self != nullptr) {
                self->OnClick();
            }
            return 0;

        case WM_RBUTTONUP:
            if (self != nullptr) {
                self->HideNow();
            }
            return 0;

        case WM_TIMER:
            if (self != nullptr) {
                if (wparam == kDismissTimerId) {
                    self->StartFadeOut();
                    return 0;
                }
                if (wparam == kFadeTimerId) {
                    self->StepFade();
                    return 0;
                }
            }
            break;

        // The card is sized for its monitor before it is placed there, so
        // the size the system suggests on a DPI change is not wanted.
        case WM_DPICHANGED:
            return 0;

        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

bool Thumbnail::EnsureWindow() {
    if (hwnd_) {
        return true;
    }

    if (!g_classRegistered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &Thumbnail::WndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = kThumbnailClass;
        // The hand says the card does something when clicked.
        wc.hCursor = LoadCursorW(nullptr, IDC_HAND);
        // Between the window becoming visible and its first WM_PAINT the
        // system fills it with this; the card colour keeps that gap invisible.
        // The class owns the brush and it is released with the class.
        wc.hbrBackground = CreateSolidBrush(kCardBack);
        if (RegisterClassExW(&wc) == 0) {
            SC_LOG(L"[thumbnail] RegisterClassEx failed err=%lu", GetLastError());
            return false;
        }
        g_classRegistered = true;
    }

    // WS_EX_LAYERED for the fades only; the content is painted normally.
    hwnd_ = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED, kThumbnailClass,
        L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, GetModuleHandleW(nullptr), this);
    if (!hwnd_) {
        SC_LOG(L"[thumbnail] CreateWindowEx failed err=%lu", GetLastError());
        return false;
    }

    // Rounded corners and the edge come from DWM. The attribute does not exist
    // before Windows 11, where the call fails and the card stays square;
    // nothing else depends on it.
    const DWM_WINDOW_CORNER_PREFERENCE corner = DWMWCP_ROUNDSMALL;
    const HRESULT hr =
        DwmSetWindowAttribute(hwnd_, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
    SC_LOG(L"[thumbnail] window created; corner preference hr=0x%08lX",
           static_cast<unsigned long>(hr));
    return true;
}

bool Thumbnail::BuildCard(const Bitmap32& image, UINT dpi) {
    const int scale = static_cast<int>(dpi);
    const SIZE fit = FitInside(image.width, image.height, MulDiv(kMaxImageWidthDip, scale, 96),
                               MulDiv(kMaxImageHeightDip, scale, 96));
    const int imageWidth = static_cast<int>(fit.cx);
    const int imageHeight = static_cast<int>(fit.cy);
    const int padding = MulDiv(kPaddingDip, scale, 96);
    const int minSide = MulDiv(kMinCardDip, scale, 96);
    const int width = std::max(imageWidth + 2 * padding, minSide);
    const int height = std::max(imageHeight + 2 * padding, minSide);

    const std::vector<uint32_t> scaled = ScaleImage(image, imageWidth, imageHeight);
    if (scaled.empty()) {
        return false;
    }

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;  // top-down, rows in the same order as the capture
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    wil::unique_hbitmap card{CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0)};
    if (!card || bits == nullptr) {
        SC_LOG(L"[thumbnail] CreateDIBSection failed");
        return false;
    }

    const uint32_t back = kCardPixel;
    auto* dst = static_cast<uint32_t*>(bits);
    std::fill(dst, dst + static_cast<size_t>(width) * height, back);

    const int left = (width - imageWidth) / 2;
    const int top = (height - imageHeight) / 2;
    for (int y = 0; y < imageHeight; ++y) {
        const uint32_t* src = scaled.data() + static_cast<size_t>(y) * imageWidth;
        uint32_t* row = dst + static_cast<size_t>(top + y) * width + left;
        for (int x = 0; x < imageWidth; ++x) {
            row[x] = BlendOnto(src[x], back);
        }
    }

    card_ = std::move(card);
    cardWidth_ = width;
    cardHeight_ = height;
    return true;
}

void Thumbnail::Show(const Bitmap32& image, const std::wstring& path) {
    if (!image.Valid() || path.empty() || !EnsureWindow()) {
        return;
    }

    const Stopwatch watch;
    const TaskbarPlace place = FindTaskbar();
    UINT dpiX = 96;
    UINT dpiY = 96;
    if (place.monitor == nullptr ||
        FAILED(GetDpiForMonitor(place.monitor, MDT_EFFECTIVE_DPI, &dpiX, &dpiY))) {
        dpiX = 96;
    }
    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    if (place.monitor == nullptr || !GetMonitorInfoW(place.monitor, &monitor)) {
        SC_LOG(L"[thumbnail] taskbar monitor not found; not shown.");
        return;
    }

    if (!BuildCard(image, dpiX)) {
        SC_LOG(L"[thumbnail] card could not be built; not shown.");
        HideNow();
        return;
    }
    const double buildMs = watch.ElapsedMs();

    const POINT at = CornerFor(monitor.rcWork, place.edge, cardWidth_, cardHeight_,
                               MulDiv(kMarginDip, static_cast<int>(dpiX), 96));
    path_ = path;

    // A preview already up is replaced in place, without fading in again.
    const bool wasVisible = visible_;
    KillTimer(hwnd_, kFadeTimerId);
    if (wasVisible) {
        fade_ = Fade::kNone;
        SetLayeredWindowAttributes(hwnd_, 0, 255, LWA_ALPHA);
    } else {
        hovered_ = false;
        fade_ = Fade::kIn;
        fadeStep_ = 0;
        // Before the window is shown: a layered window without its
        // attributes set is not drawn at all.
        SetLayeredWindowAttributes(hwnd_, 0, kFadeInStart, LWA_ALPHA);
    }

    SetWindowPos(hwnd_, HWND_TOPMOST, at.x, at.y, cardWidth_, cardHeight_,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    visible_ = true;
    InvalidateRect(hwnd_, nullptr, FALSE);
    UpdateWindow(hwnd_);

    if (fade_ == Fade::kIn) {
        SetTimer(hwnd_, kFadeTimerId, kFadeStepMs, nullptr);
    }
    // A pointer resting on the card holds it; leaving starts the countdown.
    if (hovered_) {
        KillTimer(hwnd_, kDismissTimerId);
    } else {
        SetTimer(hwnd_, kDismissTimerId, kShowMs, nullptr);
    }

    SC_LOG(L"[thumbnail] shown %dx%d at (%ld,%ld) dpi=%u edge=%u%s  build %.2f ms total %.2f ms",
           cardWidth_, cardHeight_, at.x, at.y, dpiX, place.edge,
           wasVisible ? L" (replaced)" : L"", buildMs, watch.ElapsedMs());
}

void Thumbnail::HideNow() {
    if (!hwnd_ || !visible_) {
        return;
    }
    KillTimer(hwnd_, kDismissTimerId);
    KillTimer(hwnd_, kFadeTimerId);
    ShowWindow(hwnd_, SW_HIDE);
    visible_ = false;
    hovered_ = false;
    fade_ = Fade::kNone;
    card_.reset();
    path_.clear();
}

void Thumbnail::Paint(HDC dc) {
    if (!card_) {
        return;
    }
    wil::unique_hdc memory{CreateCompatibleDC(dc)};
    if (!memory) {
        return;
    }
    // Declared after the DC, so the selection is undone before the DC goes.
    const auto selection = wil::SelectObject(memory.get(), card_.get());
    BitBlt(dc, 0, 0, cardWidth_, cardHeight_, memory.get(), 0, 0, SRCCOPY);
}

void Thumbnail::StartFadeOut() {
    KillTimer(hwnd_, kDismissTimerId);
    fade_ = Fade::kOut;
    fadeStep_ = 0;
    SetTimer(hwnd_, kFadeTimerId, kFadeStepMs, nullptr);
}

void Thumbnail::StepFade() {
    ++fadeStep_;
    int alpha = 255;
    if (fade_ == Fade::kIn) {
        if (fadeStep_ >= kFadeInSteps) {
            KillTimer(hwnd_, kFadeTimerId);
            fade_ = Fade::kNone;
            SetLayeredWindowAttributes(hwnd_, 0, 255, LWA_ALPHA);
            return;
        }
        alpha = kFadeInStart + (255 - kFadeInStart) * fadeStep_ / kFadeInSteps;
    } else if (fade_ == Fade::kOut) {
        if (fadeStep_ >= kFadeOutSteps) {
            HideNow();
            return;
        }
        alpha = 255 - 255 * fadeStep_ / kFadeOutSteps;
    } else {
        KillTimer(hwnd_, kFadeTimerId);
        return;
    }
    SetLayeredWindowAttributes(hwnd_, 0, static_cast<BYTE>(alpha), LWA_ALPHA);
}

void Thumbnail::OnMouseMove() {
    if (hovered_ || !visible_) {
        return;
    }
    hovered_ = true;
    TRACKMOUSEEVENT track{};
    track.cbSize = sizeof(track);
    track.dwFlags = TME_LEAVE;
    track.hwndTrack = hwnd_;
    TrackMouseEvent(&track);

    KillTimer(hwnd_, kDismissTimerId);
    // Caught on its way out: back to full strength, and it stays.
    if (fade_ == Fade::kOut) {
        KillTimer(hwnd_, kFadeTimerId);
        fade_ = Fade::kNone;
        SetLayeredWindowAttributes(hwnd_, 0, 255, LWA_ALPHA);
    }
}

void Thumbnail::OnMouseLeave() {
    hovered_ = false;
    if (visible_) {
        SetTimer(hwnd_, kDismissTimerId, kAfterHoverMs, nullptr);
    }
}

void Thumbnail::OnClick() {
    if (!visible_) {
        return;
    }
    // Copied first: hiding clears it.
    const std::wstring path = path_;
    HideNow();
    SC_LOG(L"[thumbnail] clicked");
    RevealInExplorer(path);
}

}  // namespace sc
