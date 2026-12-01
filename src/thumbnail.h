#pragma once

#include <windows.h>
#include <wil/resource.h>

#include <string>

namespace sc {

struct Bitmap32;

// A small preview of the last capture, shown for a few seconds in the corner
// of the work area next to the tray.
//
// Clicking it opens Explorer with the saved file selected; right-clicking it
// dismisses it. Hovering holds it on screen, so it never disappears from
// under a click that is on its way.
//
// It never takes focus. The application the capture came from stays active,
// so pasting the capture straight away works the same as without a preview.
//
// A new capture replaces it rather than stacking a second one.
class Thumbnail {
public:
    Thumbnail() = default;
    ~Thumbnail();

    Thumbnail(const Thumbnail&) = delete;
    Thumbnail& operator=(const Thumbnail&) = delete;

    // Builds the preview from the capture and shows it. path is the file the
    // capture was saved to, which is what a click reveals.
    void Show(const Bitmap32& image, const std::wstring& path);

    // Takes it down at once, without the fade. Used when a new capture is
    // about to start: the preview must not end up in the next frozen frame,
    // and a click with the modifier held must not pick it as a window.
    void HideNow();

    bool Visible() const { return visible_; }

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);
    bool EnsureWindow();
    bool BuildCard(const Bitmap32& image, UINT dpi);
    void Paint(HDC dc);
    void StartFadeOut();
    void StepFade();
    void OnMouseMove();
    void OnMouseLeave();
    void OnClick();

    HWND hwnd_ = nullptr;
    bool visible_ = false;
    bool hovered_ = false;

    // The card: the scaled capture centred on its background, the whole
    // window in one bitmap so a repaint is a single copy.
    wil::unique_hbitmap card_;
    int cardWidth_ = 0;
    int cardHeight_ = 0;

    std::wstring path_;

    enum class Fade { kNone, kIn, kOut };
    Fade fade_ = Fade::kNone;
    int fadeStep_ = 0;
};

}  // namespace sc
