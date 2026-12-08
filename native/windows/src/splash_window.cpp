#include "splash_window.hpp"
#include "win_util.hpp"

#include <dwmapi.h>

#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#ifndef DWMWA_BORDER_COLOR
#define DWMWA_BORDER_COLOR 34
#endif
#ifndef DWMWCP_ROUND
#define DWMWCP_ROUND 2
#endif

namespace {
constexpr const wchar_t* kSplashClass = L"DesktopWebViewSplash";
constexpr int kSplashWidth = 360;
constexpr int kSplashHeight = 240;
constexpr int kIconSize = 128;
// Matches Windows 11 DWMWCP_ROUND (8 DIP corner radius).
constexpr int kCornerRadius = 8;
constexpr int kFontSizePt = 11;
constexpr COLORREF kSplashBg = RGB(220, 220, 220);
constexpr COLORREF kSplashBorder = RGB(168, 168, 168);
constexpr COLORREF kSplashText = RGB(32, 32, 32);
bool g_class_registered = false;
HBRUSH g_bg_brush = nullptr;

HBRUSH splash_bg_brush() {
  if (!g_bg_brush) g_bg_brush = CreateSolidBrush(kSplashBg);
  return g_bg_brush;
}

int scale_dpi(int px, UINT dpi) { return MulDiv(px, static_cast<int>(dpi), 96); }

UINT query_window_dpi(HWND hwnd) {
  using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
  static auto fn = reinterpret_cast<GetDpiForWindowFn>(
      GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"));
  if (fn && hwnd) {
    UINT dpi = fn(hwnd);
    if (dpi >= 96) return dpi;
  }
  HDC hdc = GetDC(hwnd);
  UINT dpi = hdc ? static_cast<UINT>(GetDeviceCaps(hdc, LOGPIXELSY)) : 96;
  if (hdc) ReleaseDC(hwnd, hdc);
  return dpi >= 96 ? dpi : 96;
}

class ScopedPerMonitorDpiV2 {
 public:
  ScopedPerMonitorDpiV2() {
    using SetThreadDpiAwarenessContextFn = DPI_AWARENESS_CONTEXT(WINAPI*)(DPI_AWARENESS_CONTEXT);
    fn_ = reinterpret_cast<SetThreadDpiAwarenessContextFn>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetThreadDpiAwarenessContext"));
    if (fn_) {
      prev_ = fn_(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    }
  }
  ~ScopedPerMonitorDpiV2() {
    if (fn_ && prev_) fn_(prev_);
  }

 private:
  using SetThreadDpiAwarenessContextFn = DPI_AWARENESS_CONTEXT(WINAPI*)(DPI_AWARENESS_CONTEXT);
  SetThreadDpiAwarenessContextFn fn_ = nullptr;
  DPI_AWARENESS_CONTEXT prev_ = nullptr;
};

bool ensure_gdiplus() {
  static ULONG_PTR token = 0;
  static bool ready = false;
  if (ready) return true;
  Gdiplus::GdiplusStartupInput input;
  ready = Gdiplus::GdiplusStartup(&token, &input, nullptr) == Gdiplus::Ok;
  return ready;
}

bool is_raster_image_path(const std::wstring& path) {
  return ends_with_ignore_case(path, L".png") || ends_with_ignore_case(path, L".jpg") ||
         ends_with_ignore_case(path, L".jpeg") || ends_with_ignore_case(path, L".bmp") ||
         ends_with_ignore_case(path, L".gif");
}

void add_rounded_rect(Gdiplus::GraphicsPath& path, Gdiplus::REAL x, Gdiplus::REAL y,
                      Gdiplus::REAL w, Gdiplus::REAL h, Gdiplus::REAL radius) {
  const Gdiplus::REAL d = radius * 2.0f;
  path.AddArc(x, y, d, d, 180.0f, 90.0f);
  path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
  path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
  path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
  path.CloseFigure();
}
}  // namespace

void SplashWindow::register_class() {
  if (g_class_registered) return;
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  // CS_DROPSHADOW: system drop shadow on borderless WS_POPUP (DWM composition).
  wc.style = CS_DROPSHADOW;
  wc.lpfnWndProc = SplashWindow::WndProc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.hbrBackground = splash_bg_brush();
  wc.lpszClassName = kSplashClass;
  wc.hIcon = extract_module_icon();
  wc.hIconSm = extract_module_icon();
  RegisterClassExW(&wc);
  g_class_registered = true;
}

SplashWindow::SplashWindow() = default;

SplashWindow::~SplashWindow() { dismiss(); }

void SplashWindow::clear_logo() {
  if (image_) {
    delete image_;
    image_ = nullptr;
  }
  if (icon_ && owns_icon_) DestroyIcon(icon_);
  icon_ = nullptr;
  owns_icon_ = false;
}

void SplashWindow::clear_font() {
  if (font_) {
    DeleteObject(font_);
    font_ = nullptr;
  }
}

void SplashWindow::ensure_font() {
  if (font_) return;

  LOGFONTW lf{};
  NONCLIENTMETRICSW ncm{};
  ncm.cbSize = sizeof(ncm);
  if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0) &&
      ncm.lfMessageFont.lfFaceName[0] != L'\0') {
    lf = ncm.lfMessageFont;
  } else {
    wcsncpy_s(lf.lfFaceName, L"Segoe UI", _TRUNCATE);
  }
  lf.lfHeight = -MulDiv(kFontSizePt, static_cast<int>(dpi_), 72);
  lf.lfWidth = 0;
  lf.lfWeight = FW_NORMAL;
  lf.lfItalic = FALSE;
  lf.lfUnderline = FALSE;
  lf.lfStrikeOut = FALSE;
  lf.lfOutPrecision = OUT_TT_PRECIS;
  lf.lfQuality = CLEARTYPE_QUALITY;
  font_ = CreateFontIndirectW(&lf);
}

void SplashWindow::apply_window_frame(HWND hwnd) {
  const int corner_pref = DWMWCP_ROUND;
  if (SUCCEEDED(DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner_pref,
                                      sizeof(corner_pref)))) {
    const COLORREF border_color = kSplashBorder;
    DwmSetWindowAttribute(hwnd, DWMWA_BORDER_COLOR, &border_color, sizeof(border_color));
    return;
  }

  // Fallback for pre-Windows 11 systems where DWMWA_WINDOW_CORNER_PREFERENCE
  // is unsupported: clip the popup to a rounded rectangle region.
  RECT rc{};
  GetWindowRect(hwnd, &rc);
  const int w = rc.right - rc.left;
  const int h = rc.bottom - rc.top;
  const int diameter = scale_dpi(kCornerRadius * 2, dpi_);
  HRGN rgn = CreateRoundRectRgn(0, 0, w + 1, h + 1, diameter, diameter);
  if (rgn) {
    if (!SetWindowRgn(hwnd, rgn, TRUE)) {
      DeleteObject(rgn);
    }
  }
}

void SplashWindow::load_icon(const std::optional<std::wstring>& icon_path) {
  clear_logo();

  if (icon_path && !icon_path->empty()) {
    if (is_raster_image_path(*icon_path) && ensure_gdiplus()) {
      auto* img = new Gdiplus::Image(icon_path->c_str());
      if (img->GetLastStatus() == Gdiplus::Ok) {
        image_ = img;
        return;
      }
      delete img;
    }

    icon_ = load_hicon_from_file(*icon_path);
    if (icon_) {
      owns_icon_ = true;
      return;
    }
  }

  icon_ = extract_module_icon();
  owns_icon_ = icon_ != nullptr;
}

void SplashWindow::show(const std::wstring& status, const std::optional<std::wstring>& icon_path) {
  status_ = status;
  if (hwnd_) {
    if (icon_path) load_icon(icon_path);
    InvalidateRect(hwnd_, nullptr, TRUE);
    ShowWindow(hwnd_, SW_SHOW);
    UpdateWindow(hwnd_);
    return;
  }

  register_class();
  load_icon(icon_path);

  ScopedPerMonitorDpiV2 dpi_scope;
  dpi_ = query_window_dpi(nullptr);

  RECT work{};
  SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
  int width = scale_dpi(kSplashWidth, dpi_);
  int height = scale_dpi(kSplashHeight, dpi_);
  int x = work.left + ((work.right - work.left) - width) / 2;
  int y = work.top + ((work.bottom - work.top) - height) / 2;

  hwnd_ = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kSplashClass, L"", WS_POPUP, x, y,
                          width, height, nullptr, nullptr, GetModuleHandleW(nullptr), this);
  if (!hwnd_) return;

  const UINT actual_dpi = query_window_dpi(hwnd_);
  if (actual_dpi != dpi_) {
    dpi_ = actual_dpi;
    width = scale_dpi(kSplashWidth, dpi_);
    height = scale_dpi(kSplashHeight, dpi_);
    x = work.left + ((work.right - work.left) - width) / 2;
    y = work.top + ((work.bottom - work.top) - height) / 2;
    SetWindowPos(hwnd_, nullptr, x, y, width, height, SWP_NOZORDER | SWP_NOACTIVATE);
  }

  apply_window_frame(hwnd_);
  ensure_font();
  ShowWindow(hwnd_, SW_SHOW);
  UpdateWindow(hwnd_);
}

void SplashWindow::set_status(const std::wstring& status) {
  status_ = status;
  if (!hwnd_) return;
  InvalidateRect(hwnd_, nullptr, TRUE);
  UpdateWindow(hwnd_);
}

void SplashWindow::dismiss() {
  if (hwnd_) {
    SetWindowLongPtrW(hwnd_, GWLP_USERDATA, 0);
    DestroyWindow(hwnd_);
    hwnd_ = nullptr;
  }
  clear_font();
  clear_logo();
}

LRESULT CALLBACK SplashWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  SplashWindow* self = nullptr;
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
    self = static_cast<SplashWindow*>(cs->lpCreateParams);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    self->hwnd_ = hwnd;
  } else {
    self = reinterpret_cast<SplashWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  }
  if (!self) return DefWindowProcW(hwnd, msg, wParam, lParam);
  return self->on_message(hwnd, msg, wParam, lParam);
}

LRESULT SplashWindow::on_message(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  switch (msg) {
    case WM_ERASEBKGND:
      return 1;
    case WM_PAINT:
      paint(hwnd);
      return 0;
    case WM_CLOSE:
      // Splash is not user-dismissible; host owns lifetime.
      return 0;
    case WM_DESTROY:
      hwnd_ = nullptr;
      return 0;
    default:
      return DefWindowProcW(hwnd, msg, wParam, lParam);
  }
}

void SplashWindow::paint(HWND hwnd) {
  PAINTSTRUCT ps{};
  HDC hdc = BeginPaint(hwnd, &ps);

  RECT client{};
  GetClientRect(hwnd, &client);
  FillRect(hdc, &client, splash_bg_brush());

  const int icon_size = scale_dpi(kIconSize, dpi_);
  const int icon_x = (client.right - icon_size) / 2;
  const int icon_y = scale_dpi(32, dpi_);

  if (image_) {
    Gdiplus::Graphics graphics(hdc);
    graphics.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
    graphics.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
    // HQ bicubic reads past the source edge. TileFlipXY repeats those texels
    // so the sample is not transparent black (dark halo on the gray splash).
    Gdiplus::ImageAttributes attrs;
    attrs.SetWrapMode(Gdiplus::WrapModeTileFlipXY);
    const Gdiplus::Rect dest(icon_x, icon_y, icon_size, icon_size);
    graphics.DrawImage(image_, dest, 0, 0, static_cast<INT>(image_->GetWidth()),
                       static_cast<INT>(image_->GetHeight()), Gdiplus::UnitPixel, &attrs);
  } else if (icon_) {
    DrawIconEx(hdc, icon_x, icon_y, icon_, icon_size, icon_size, 0, nullptr, DI_NORMAL);
  }

  ensure_font();
  HFONT old_font = font_ ? static_cast<HFONT>(SelectObject(hdc, font_)) : nullptr;

  const int pad_x = scale_dpi(16, dpi_);
  const int text_gap = scale_dpi(18, dpi_);
  RECT text_rc{pad_x, icon_y + icon_size + text_gap, client.right - pad_x, client.bottom - pad_x};
  SetBkMode(hdc, TRANSPARENT);
  SetTextColor(hdc, kSplashText);
  DrawTextW(hdc, status_.c_str(), static_cast<int>(status_.size()), &text_rc,
            DT_CENTER | DT_TOP | DT_WORDBREAK | DT_NOPREFIX);

  if (old_font) SelectObject(hdc, old_font);

  // DWM clips WS_POPUP to rounded corners on Windows 11, but does not paint a
  // visible non-client border on a borderless WS_POPUP; draw an anti-aliased
  // hairline matching the 8 DIP corner radius so the frame is crisp everywhere.
  if (ensure_gdiplus()) {
    Gdiplus::Graphics graphics(hdc);
    graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
    const Gdiplus::REAL stroke = static_cast<Gdiplus::REAL>(scale_dpi(1, dpi_));
    const Gdiplus::REAL inset = stroke * 0.5f;
    const Gdiplus::REAL radius = static_cast<Gdiplus::REAL>(scale_dpi(kCornerRadius, dpi_)) - inset;
    Gdiplus::GraphicsPath border_path;
    add_rounded_rect(border_path, inset, inset,
                     static_cast<Gdiplus::REAL>(client.right) - stroke,
                     static_cast<Gdiplus::REAL>(client.bottom) - stroke, radius);
    Gdiplus::Pen pen(Gdiplus::Color(255, GetRValue(kSplashBorder), GetGValue(kSplashBorder),
                                    GetBValue(kSplashBorder)),
                     stroke);
    graphics.DrawPath(&pen, &border_path);
  }

  EndPaint(hwnd, &ps);
}
