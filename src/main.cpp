#include <windows.h>
#include <shellapi.h>
#include <dwmapi.h>
#include <shellscalingapi.h>
#include "monitors.h"

namespace {

constexpr UINT WM_TRAY = WM_APP + 1;
constexpr UINT kTrayIconId = 1;
constexpr UINT kCmdExit = 1;
constexpr DWORD kDebounceMs = 250;

#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#ifndef DWMWCP_ROUND
#define DWMWCP_ROUND 2
#endif

// 布局常量（DIP）
constexpr int kPopW = 320;
constexpr int kMargin = 16;
constexpr int kRowH = 60;
constexpr int kNameH = 22;
constexpr int kSliderH = 30;
constexpr int kRowGap = 8;
constexpr int kValW = 44;
constexpr int kEdgePad = 12;

typedef BOOL (WINAPI *PFN_SetDpiCtx)(DPI_AWARENESS_CONTEXT);
typedef int  (WINAPI *PFN_GetSMForDpi)(int, UINT);
typedef BOOL (WINAPI *PFN_SPIForDpi)(UINT, UINT, PVOID, UINT, UINT);

static PFN_SetDpiCtx g_pSetDpiCtx = nullptr;
static PFN_GetSMForDpi g_pGetSMForDpi = nullptr;
static PFN_SPIForDpi g_pSPIForDpi = nullptr;
static bool g_drawBorder = false;

static HWND g_hwnd = nullptr;
static UINT g_wmTaskbarCreated = 0;
static HICON g_trayIcon = nullptr;
static HANDLE g_hMutex = nullptr;
static HANDLE g_hWake = nullptr;
static HANDLE g_hQuit = nullptr;
static HANDLE g_hWorker = nullptr;

static SRWLOCK g_lock = SRWLOCK_INIT;
static MonList g_list = {};

static bool g_visible = false;
static DWORD g_hideTick = 0;
static int g_dpi = 96;
static int g_popW = kPopW;
static int g_popH = 100;
static int g_dragRow = -1;
static int g_focusRow = 0;
static int g_wheelAcc = 0;

static bool g_appLight = false;
static COLORREF g_accent = RGB(0, 120, 215);
static HFONT g_fontName = nullptr;
static HFONT g_fontVal = nullptr;

static HDC g_memDC = nullptr;
static HBITMAP g_dib = nullptr;
static HBITMAP g_oldBmp = nullptr;
static UINT32* g_dibBits = nullptr;
static int g_dibW = 0;
static int g_dibH = 0;

static int Dip(int v) {
  return MulDiv(v, g_dpi, 96);
}

static int Clamp(int v, int lo, int hi) {
  if (v < lo) return lo;
  if (v > hi) return hi;
  return v;
}

static int GetX(LPARAM lp) {
  return static_cast<int>(static_cast<short>(LOWORD(lp)));
}

static int GetY(LPARAM lp) {
  return static_cast<int>(static_cast<short>(HIWORD(lp)));
}

static DWORD ReadRegDword(const WCHAR* subKey, const WCHAR* value, DWORD fallback) {
  DWORD data = fallback;
  DWORD size = sizeof(data);
  if (RegGetValueW(HKEY_CURRENT_USER, subKey, value, RRF_RT_REG_DWORD, nullptr, &data, &size) != ERROR_SUCCESS) {
    return fallback;
  }
  return data;
}

static UINT GetPrimaryDpi() {
  HMONITOR hm = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
  UINT dx = 96;
  UINT dy = 96;
  if (SUCCEEDED(GetDpiForMonitor(hm, MDT_EFFECTIVE_DPI, &dx, &dy)) && dx > 0) {
    return dx;
  }
  return 96;
}

static void DestroyBackBuffer() {
  if (g_memDC) {
    if (g_oldBmp) {
      SelectObject(g_memDC, g_oldBmp);
      g_oldBmp = nullptr;
    }
    DeleteDC(g_memDC);
    g_memDC = nullptr;
  }
  if (g_dib) {
    DeleteObject(g_dib);
    g_dib = nullptr;
  }
  g_dibBits = nullptr;
  g_dibW = 0;
  g_dibH = 0;
}

static bool EnsureBackBuffer(int w, int h) {
  if (g_memDC && g_dib && g_dibW == w && g_dibH == h) {
    return true;
  }
  DestroyBackBuffer();
  HDC screen = GetDC(nullptr);
  if (!screen) {
    return false;
  }
  HDC mem = CreateCompatibleDC(screen);
  ReleaseDC(nullptr, screen);
  if (!mem) {
    return false;
  }

  BITMAPINFO bmi;
  ZeroMemory(&bmi, sizeof(bmi));
  bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bmi.bmiHeader.biWidth = w;
  bmi.bmiHeader.biHeight = -h;  // 自上而下
  bmi.bmiHeader.biPlanes = 1;
  bmi.bmiHeader.biBitCount = 32;
  bmi.bmiHeader.biCompression = BI_RGB;

  void* bits = nullptr;
  HBITMAP bmp = CreateDIBSection(mem, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
  if (!bmp || !bits) {
    if (bmp) DeleteObject(bmp);
    DeleteDC(mem);
    return false;
  }

  g_memDC = mem;
  g_dib = bmp;
  g_oldBmp = static_cast<HBITMAP>(SelectObject(mem, bmp));
  g_dibBits = static_cast<UINT32*>(bits);
  g_dibW = w;
  g_dibH = h;
  return true;
}

static void DestroyFonts() {
  if (g_fontName) {
    DeleteObject(g_fontName);
    g_fontName = nullptr;
  }
  if (g_fontVal) {
    DeleteObject(g_fontVal);
    g_fontVal = nullptr;
  }
}

static void CreateUiFonts() {
  DestroyFonts();
  NONCLIENTMETRICSW ncm;
  ZeroMemory(&ncm, sizeof(ncm));
  ncm.cbSize = sizeof(ncm);
  BOOL gotMetrics = FALSE;
  if (g_pSPIForDpi) {
    gotMetrics = g_pSPIForDpi(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0, static_cast<UINT>(g_dpi));
  } else if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0)) {
    HDC screen = GetDC(nullptr);
    if (screen) {
      int sysDpi = GetDeviceCaps(screen, LOGPIXELSY);
      ReleaseDC(nullptr, screen);
      if (sysDpi > 0) {
        ncm.lfMessageFont.lfHeight = MulDiv(ncm.lfMessageFont.lfHeight, g_dpi, sysDpi);
      }
    }
    gotMetrics = TRUE;
  }
  if (gotMetrics) {
    g_fontName = CreateFontIndirectW(&ncm.lfMessageFont);
    LOGFONTW lf = ncm.lfMessageFont;
    lf.lfWeight = FW_NORMAL;
    lstrcpynW(lf.lfFaceName, L"Segoe UI", LF_FACESIZE);
    g_fontVal = CreateFontIndirectW(&lf);
  }
  if (!g_fontName) {
    g_fontName = CreateFontW(-Dip(14), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
  }
  if (!g_fontVal) {
    g_fontVal = CreateFontW(-Dip(14), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
  }
}

static void LoadTheme() {
  DWORD appsLight = ReadRegDword(
      L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
      L"AppsUseLightTheme", 0);
  g_appLight = (appsLight != 0);
  DWORD accent = ReadRegDword(L"Software\\Microsoft\\Windows\\DWM", L"AccentColor", 0);
  g_accent = accent ? static_cast<COLORREF>(accent & 0xFFFFFFu) : RGB(0, 120, 215);
}

// ---------------- 抗锯齿绘制（4×4 超采样） ----------------

static void BlendPixel(int x, int y, BYTE r, BYTE g, BYTE b, int cov16) {
  if (cov16 <= 0 || x < 0 || y < 0 || x >= g_dibW || y >= g_dibH) {
    return;
  }
  UINT32* p = &g_dibBits[y * g_dibW + x];
  if (cov16 >= 16) {
    *p = (static_cast<UINT32>(r) << 16) | (static_cast<UINT32>(g) << 8) | static_cast<UINT32>(b);
    return;
  }
  UINT32 dst = *p;
  int dr = static_cast<int>((dst >> 16) & 0xFFu);
  int dg = static_cast<int>((dst >> 8) & 0xFFu);
  int db = static_cast<int>(dst & 0xFFu);
  int inv = 16 - cov16;
  int nr = (r * cov16 + dr * inv + 8) >> 4;
  int ng = (g * cov16 + dg * inv + 8) >> 4;
  int nb = (b * cov16 + db * inv + 8) >> 4;
  *p = (static_cast<UINT32>(nr) << 16) | (static_cast<UINT32>(ng) << 8) | static_cast<UINT32>(nb);
}

static void FillAACircle(float cx, float cy, float rad, COLORREF col) {
  BYTE r = GetRValue(col);
  BYTE g = GetGValue(col);
  BYTE b = GetBValue(col);
  float r2 = rad * rad;
  int x0 = static_cast<int>(cx - rad - 1.0f);
  int y0 = static_cast<int>(cy - rad - 1.0f);
  int x1 = static_cast<int>(cx + rad + 2.0f);
  int y1 = static_cast<int>(cy + rad + 2.0f);
  x0 = Clamp(x0, 0, g_dibW);
  y0 = Clamp(y0, 0, g_dibH);
  x1 = Clamp(x1, 0, g_dibW);
  y1 = Clamp(y1, 0, g_dibH);

  for (int y = y0; y < y1; ++y) {
    for (int x = x0; x < x1; ++x) {
      int hits = 0;
      for (int sy = 0; sy < 4; ++sy) {
        float py = static_cast<float>(y) + (static_cast<float>(sy) + 0.5f) * 0.25f - cy;
        float py2 = py * py;
        for (int sx = 0; sx < 4; ++sx) {
          float px = static_cast<float>(x) + (static_cast<float>(sx) + 0.5f) * 0.25f - cx;
          if (px * px + py2 <= r2) {
            ++hits;
          }
        }
      }
      if (hits > 0) {
        BlendPixel(x, y, r, g, b, hits);
      }
    }
  }
}

static void FillAACapsuleH(float lx, float rx, float cy, float rad, COLORREF col) {
  if (rx < lx) {
    rx = lx;
  }
  BYTE r = GetRValue(col);
  BYTE g = GetGValue(col);
  BYTE b = GetBValue(col);
  float r2 = rad * rad;
  int x0 = Clamp(static_cast<int>(lx - rad - 1.0f), 0, g_dibW);
  int y0 = Clamp(static_cast<int>(cy - rad - 1.0f), 0, g_dibH);
  int x1 = Clamp(static_cast<int>(rx + rad + 2.0f), 0, g_dibW);
  int y1 = Clamp(static_cast<int>(cy + rad + 2.0f), 0, g_dibH);

  for (int y = y0; y < y1; ++y) {
    for (int x = x0; x < x1; ++x) {
      int hits = 0;
      for (int sy = 0; sy < 4; ++sy) {
        float py = static_cast<float>(y) + (static_cast<float>(sy) + 0.5f) * 0.25f - cy;
        float py2 = py * py;
        for (int sx = 0; sx < 4; ++sx) {
          float fx = static_cast<float>(x) + (static_cast<float>(sx) + 0.5f) * 0.25f;
          float dx = 0.0f;
          if (fx < lx) dx = lx - fx;
          else if (fx > rx) dx = fx - rx;
          if (dx * dx + py2 <= r2) {
            ++hits;
          }
        }
      }
      if (hits > 0) {
        BlendPixel(x, y, r, g, b, hits);
      }
    }
  }
}

// ---------------- 托盘图标（运行时太阳图形） ----------------

static float DistToSegSq(float px, float py, float ax, float ay, float bx, float by) {
  float abx = bx - ax;
  float aby = by - ay;
  float apx = px - ax;
  float apy = py - ay;
  float denom = abx * abx + aby * aby;
  float t = (denom > 0.0f) ? ((apx * abx + apy * aby) / denom) : 0.0f;
  if (t < 0.0f) t = 0.0f;
  else if (t > 1.0f) t = 1.0f;
  float dx = apx - abx * t;
  float dy = apy - aby * t;
  return dx * dx + dy * dy;
}

static HICON CreateSunIcon() {
  UINT dpi = GetPrimaryDpi();
  int s = g_pGetSMForDpi ? g_pGetSMForDpi(SM_CXSMICON, dpi) : GetSystemMetrics(SM_CXSMICON);
  if (s < 16) s = 16;
  if (s > 128) s = 128;

  DWORD sysLight = ReadRegDword(
      L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
      L"SystemUsesLightTheme", 0);
  BYTE colVal = (sysLight != 0) ? 0 : 255;

  BITMAPINFO bmi;
  ZeroMemory(&bmi, sizeof(bmi));
  bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bmi.bmiHeader.biWidth = s;
  bmi.bmiHeader.biHeight = -s;
  bmi.bmiHeader.biPlanes = 1;
  bmi.bmiHeader.biBitCount = 32;
  bmi.bmiHeader.biCompression = BI_RGB;

  void* bits = nullptr;
  HBITMAP hbmColor = CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
  if (!hbmColor || !bits) {
    if (hbmColor) DeleteObject(hbmColor);
    return nullptr;
  }

  static const float kDirs[8][2] = {
    { 1.0f, 0.0f },
    { 0.70710678f, 0.70710678f },
    { 0.0f, 1.0f },
    { -0.70710678f, 0.70710678f },
    { -1.0f, 0.0f },
    { -0.70710678f, -0.70710678f },
    { 0.0f, -1.0f },
    { 0.70710678f, -0.70710678f }
  };

  float sf = static_cast<float>(s);
  float c = sf * 0.5f;
  float coreR = sf * 0.22f;
  float coreR2 = coreR * coreR;
  float rIn = sf * 0.34f;
  float rOut = sf * 0.46f;
  float rayHalfW = sf * 0.055f;
  if (rayHalfW < 0.75f) rayHalfW = 0.75f;
  float rayHalfW2 = rayHalfW * rayHalfW;

  UINT32* px = static_cast<UINT32*>(bits);
  for (int y = 0; y < s; ++y) {
    for (int x = 0; x < s; ++x) {
      int hits = 0;
      for (int sy = 0; sy < 4; ++sy) {
        float fy = static_cast<float>(y) + (static_cast<float>(sy) + 0.5f) * 0.25f;
        for (int sx = 0; sx < 4; ++sx) {
          float fx = static_cast<float>(x) + (static_cast<float>(sx) + 0.5f) * 0.25f;
          float dx = fx - c;
          float dy = fy - c;
          if (dx * dx + dy * dy <= coreR2) {
            ++hits;
            continue;
          }
          for (int k = 0; k < 8; ++k) {
            float ax = c + kDirs[k][0] * rIn;
            float ay = c + kDirs[k][1] * rIn;
            float bx = c + kDirs[k][0] * rOut;
            float by = c + kDirs[k][1] * rOut;
            if (DistToSegSq(fx, fy, ax, ay, bx, by) <= rayHalfW2) {
              ++hits;
              break;
            }
          }
        }
      }
      if (hits > 0) {
        UINT32 a = static_cast<UINT32>((hits * 255 + 8) >> 4);
        // 直通 alpha（不预乘）
        px[y * s + x] = (a << 24) |
                        (static_cast<UINT32>(colVal) << 16) |
                        (static_cast<UINT32>(colVal) << 8) |
                        static_cast<UINT32>(colVal);
      } else {
        px[y * s + x] = 0;
      }
    }
  }

  int stride = ((s + 15) / 16) * 2;
  SIZE_T maskBytes = static_cast<SIZE_T>(stride) * static_cast<SIZE_T>(s);
  void* mask = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, maskBytes);
  HBITMAP hbmMask = CreateBitmap(s, s, 1, 1, mask);
  if (mask) {
    HeapFree(GetProcessHeap(), 0, mask);
  }
  if (!hbmMask) {
    DeleteObject(hbmColor);
    return nullptr;
  }

  ICONINFO ii;
  ii.fIcon = TRUE;
  ii.xHotspot = 0;
  ii.yHotspot = 0;
  ii.hbmMask = hbmMask;
  ii.hbmColor = hbmColor;
  HICON hIcon = CreateIconIndirect(&ii);

  DeleteObject(hbmMask);
  DeleteObject(hbmColor);
  return hIcon;
}

static void FillNid(NOTIFYICONDATAW* nid) {
  ZeroMemory(nid, sizeof(*nid));
  nid->cbSize = sizeof(*nid);
  nid->hWnd = g_hwnd;
  nid->uID = kTrayIconId;
}

static void TrayAdd() {
  if (!g_trayIcon) {
    g_trayIcon = CreateSunIcon();
  }
  NOTIFYICONDATAW nid;
  FillNid(&nid);
  nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
  nid.uCallbackMessage = WM_TRAY;
  nid.hIcon = g_trayIcon;
  lstrcpynW(nid.szTip, L"StarLight 亮度", ARRAYSIZE(nid.szTip));
  Shell_NotifyIconW(NIM_ADD, &nid);
  nid.uVersion = NOTIFYICON_VERSION_4;
  Shell_NotifyIconW(NIM_SETVERSION, &nid);
}

static void TrayRefreshIcon() {
  HICON newIcon = CreateSunIcon();
  if (!newIcon) {
    return;
  }
  if (g_trayIcon) {
    DestroyIcon(g_trayIcon);
  }
  g_trayIcon = newIcon;
  NOTIFYICONDATAW nid;
  FillNid(&nid);
  nid.uFlags = NIF_ICON;
  nid.hIcon = g_trayIcon;
  Shell_NotifyIconW(NIM_MODIFY, &nid);
}

static void TrayDelete() {
  NOTIFYICONDATAW nid;
  FillNid(&nid);
  Shell_NotifyIconW(NIM_DELETE, &nid);
  if (g_trayIcon) {
    DestroyIcon(g_trayIcon);
    g_trayIcon = nullptr;
  }
}

// ---------------- 几何计算 ----------------

static void GetRowRects(int row, int* trackX0, int* trackX1, int* trackCy, int* rowTop) {
  int margin = Dip(kMargin);
  int rowH = Dip(kRowH);
  int nameH = Dip(kNameH);
  int sliderH = Dip(kSliderH);
  int gap = Dip(kRowGap);
  int valW = Dip(kValW);

  int top = margin + row * (rowH + gap);
  *rowTop = top;
  *trackX0 = margin;
  *trackX1 = g_popW - margin - valW;
  *trackCy = top + nameH + sliderH / 2;
}

static int ValueFromX(int x, int x0, int x1) {
  if (x1 <= x0) return 0;
  int pct = MulDiv(x - x0, 100, x1 - x0);
  return Clamp(pct, 0, 100);
}

// ---------------- 绘制弹窗 ----------------

static void PaintPopup(HDC hdc) {
  if (!EnsureBackBuffer(g_popW, g_popH)) {
    return;
  }

  COLORREF bgCol = g_appLight ? RGB(243, 243, 243) : RGB(32, 32, 32);
  COLORREF fgCol = g_appLight ? RGB(0, 0, 0) : RGB(255, 255, 255);
  COLORREF mutedCol = g_appLight ? RGB(110, 110, 110) : RGB(150, 150, 150);
  COLORREF trackBg = g_appLight ? RGB(196, 196, 196) : RGB(90, 90, 90);
  COLORREF thumbOuter = g_appLight ? RGB(255, 255, 255) : RGB(69, 69, 69);

  RECT full = { 0, 0, g_popW, g_popH };
  HBRUSH brBg = CreateSolidBrush(bgCol);
  FillRect(g_memDC, &full, brBg);
  DeleteObject(brBg);

  SetBkMode(g_memDC, TRANSPARENT);
  HFONT oldFont = static_cast<HFONT>(SelectObject(g_memDC, g_fontName));

  int margin = Dip(kMargin);
  int nameH = Dip(kNameH);
  int sliderH = Dip(kSliderH);
  int valW = Dip(kValW);

  if (g_list.count == 0) {
    SetTextColor(g_memDC, mutedCol);
    RECT rc = { margin, margin, g_popW - margin, g_popH - margin };
    DrawTextW(g_memDC, L"未检测到显示器", -1, &rc, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
  } else {
    float trackRad = static_cast<float>(Dip(4)) * 0.5f;
    if (trackRad < 1.5f) trackRad = 1.5f;
    float outerR = static_cast<float>(Dip(9));
    float innerIdleR = static_cast<float>(Dip(5));
    float innerDragR = static_cast<float>(Dip(6));

    // 先画所有文字，避免后续像素混合被 GDI 覆盖
    for (int i = 0; i < g_list.count; ++i) {
      const Mon& m = g_list.items[i];
      int x0 = 0, x1 = 0, cy = 0, top = 0;
      GetRowRects(i, &x0, &x1, &cy, &top);

      SelectObject(g_memDC, g_fontName);
      SetTextColor(g_memDC, fgCol);
      RECT rcName = { margin, top, g_popW - margin, top + nameH };
      DrawTextW(g_memDC, m.name, -1, &rcName, DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_END_ELLIPSIS | DT_NOPREFIX);

      if (m.kind == K_NONE) {
        SetTextColor(g_memDC, mutedCol);
        RECT rcUn = { margin, top + nameH, g_popW - margin, top + nameH + sliderH };
        DrawTextW(g_memDC, L"不支持亮度调节", -1, &rcUn, DT_SINGLELINE | DT_VCENTER | DT_LEFT);
      } else {
        LONG v = InterlockedCompareExchange(&g_list.items[i].target, 0, 0);
        WCHAR numBuf[16];
        wsprintfW(numBuf, L"%d", static_cast<int>(v));
        SelectObject(g_memDC, g_fontVal);
        SetTextColor(g_memDC, fgCol);
        RECT rcVal = { g_popW - margin - valW, top + nameH, g_popW - margin, top + nameH + sliderH };
        DrawTextW(g_memDC, numBuf, -1, &rcVal, DT_SINGLELINE | DT_VCENTER | DT_RIGHT);
      }
    }

    // 刷新 GDI 后再直接往 DIB 写抗锯齿图形
    GdiFlush();

    for (int i = 0; i < g_list.count; ++i) {
      const Mon& m = g_list.items[i];
      if (m.kind == K_NONE) {
        continue;
      }
      int x0 = 0, x1 = 0, cy = 0, top = 0;
      GetRowRects(i, &x0, &x1, &cy, &top);
      LONG v = InterlockedCompareExchange(&g_list.items[i].target, 0, 0);
      int pct = Clamp(static_cast<int>(v), 0, 100);

      float lx = static_cast<float>(x0) + outerR;
      float rx = static_cast<float>(x1) - outerR;
      if (rx < lx) rx = lx;
      float fcy = static_cast<float>(cy);
      float tx = lx + (rx - lx) * (static_cast<float>(pct) / 100.0f);

      // 未填充轨道 + 已填充轨道
      FillAACapsuleH(lx, rx, fcy, trackRad, trackBg);
      if (pct > 0) {
        FillAACapsuleH(lx, tx, fcy, trackRad, g_accent);
      }

      // 滑块头
      float innerR = (g_dragRow == i) ? innerDragR : innerIdleR;
      FillAACircle(tx, fcy, outerR, thumbOuter);
      FillAACircle(tx, fcy, innerR, g_accent);
    }
  }

  SelectObject(g_memDC, oldFont);
  if (g_drawBorder) {
    COLORREF borderCol = g_appLight ? RGB(190, 190, 190) : RGB(70, 70, 70);
    HBRUSH brBorder = CreateSolidBrush(borderCol);
    if (brBorder) {
      FrameRect(g_memDC, &full, brBorder);
      DeleteObject(brBorder);
    }
  }
  BitBlt(hdc, 0, 0, g_popW, g_popH, g_memDC, 0, 0, SRCCOPY);
}

// ---------------- 弹窗显示/隐藏与输入 ----------------

static void HidePopup() {
  if (!g_visible) {
    return;
  }
  g_visible = false;
  g_dragRow = -1;
  g_wheelAcc = 0;
  if (GetCapture() == g_hwnd) {
    ReleaseCapture();
  }
  ShowWindow(g_hwnd, SW_HIDE);

  AcquireSRWLockExclusive(&g_lock);
  ApplyPending(&g_list);
  FreeList(&g_list);
  ReleaseSRWLockExclusive(&g_lock);

  DestroyFonts();
  DestroyBackBuffer();
  HeapCompact(GetProcessHeap(), 0);
  SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
}

static void ShowPopup() {
  if (g_visible) {
    return;
  }

  // 取托盘图标位置（失败则回退到光标）
  NOTIFYICONIDENTIFIER nii;
  ZeroMemory(&nii, sizeof(nii));
  nii.cbSize = sizeof(nii);
  nii.hWnd = g_hwnd;
  nii.uID = kTrayIconId;
  RECT rcIcon;
  ZeroMemory(&rcIcon, sizeof(rcIcon));
  if (FAILED(Shell_NotifyIconGetRect(&nii, &rcIcon))) {
    POINT pt;
    GetCursorPos(&pt);
    rcIcon.left = pt.x;
    rcIcon.top = pt.y;
    rcIcon.right = pt.x;
    rcIcon.bottom = pt.y;
  }

  HMONITOR hm = MonitorFromRect(&rcIcon, MONITOR_DEFAULTTONEAREST);
  MONITORINFO mi;
  ZeroMemory(&mi, sizeof(mi));
  mi.cbSize = sizeof(mi);
  GetMonitorInfoW(hm, &mi);

  UINT dx = 96;
  UINT dy = 96;
  if (SUCCEEDED(GetDpiForMonitor(hm, MDT_EFFECTIVE_DPI, &dx, &dy)) && dx > 0) {
    g_dpi = static_cast<int>(dx);
  } else {
    g_dpi = 96;
  }

  LoadTheme();
  CreateUiFonts();

  AcquireSRWLockExclusive(&g_lock);
  FreeList(&g_list);
  BuildList(&g_list);
  ReleaseSRWLockExclusive(&g_lock);

  g_focusRow = 0;
  for (int i = 0; i < g_list.count; ++i) {
    if (g_list.items[i].kind != K_NONE) {
      g_focusRow = i;
      break;
    }
  }
  g_dragRow = -1;
  g_wheelAcc = 0;

  int margin = Dip(kMargin);
  g_popW = Dip(kPopW);
  if (g_list.count == 0) {
    g_popH = margin * 2 + Dip(kSliderH);
  } else {
    g_popH = margin * 2 + g_list.count * Dip(kRowH) + (g_list.count - 1) * Dip(kRowGap);
  }

  int pad = Dip(kEdgePad);
  int iconCx = (rcIcon.left + rcIcon.right) / 2;
  int iconCy = (rcIcon.top + rcIcon.bottom) / 2;
  int x = iconCx - g_popW / 2;
  int y = iconCy - g_popH / 2;

  if (mi.rcWork.bottom < mi.rcMonitor.bottom) {
    // 任务栏在底部
    y = mi.rcWork.bottom - g_popH - pad;
  } else if (mi.rcWork.top > mi.rcMonitor.top) {
    // 任务栏在顶部
    y = mi.rcWork.top + pad;
  } else if (mi.rcWork.left > mi.rcMonitor.left) {
    // 任务栏在左侧
    x = mi.rcWork.left + pad;
  } else if (mi.rcWork.right < mi.rcMonitor.right) {
    // 任务栏在右侧
    x = mi.rcWork.right - g_popW - pad;
  } else {
    y = mi.rcWork.bottom - g_popH - pad;
  }

  x = Clamp(x, mi.rcWork.left + pad, mi.rcWork.right - g_popW - pad);
  y = Clamp(y, mi.rcWork.top + pad, mi.rcWork.bottom - g_popH - pad);

  g_visible = true;
  SetWindowPos(g_hwnd, HWND_TOPMOST, x, y, g_popW, g_popH, SWP_SHOWWINDOW);
  SetForegroundWindow(g_hwnd);
  InvalidateRect(g_hwnd, nullptr, FALSE);
}

static void SetRowValue(int row, int v) {
  if (row < 0 || row >= g_list.count || g_list.items[row].kind == K_NONE) {
    return;
  }
  v = Clamp(v, 0, 100);
  LONG prev = InterlockedExchange(&g_list.items[row].target, static_cast<LONG>(v));
  if (prev != v) {
    SetEvent(g_hWake);
    InvalidateRect(g_hwnd, nullptr, FALSE);
  }
}

static void StepRowValue(int row, int delta) {
  if (row < 0 || row >= g_list.count || g_list.items[row].kind == K_NONE) {
    return;
  }
  LONG cur = InterlockedCompareExchange(&g_list.items[row].target, 0, 0);
  SetRowValue(row, static_cast<int>(cur) + delta);
}

static int HitTestRow(int x, int y) {
  int nameH = Dip(kNameH);
  int sliderH = Dip(kSliderH);
  for (int i = 0; i < g_list.count; ++i) {
    if (g_list.items[i].kind == K_NONE) {
      continue;
    }
    int x0 = 0, x1 = 0, cy = 0, top = 0;
    GetRowRects(i, &x0, &x1, &cy, &top);
    if (x >= x0 && x <= x1 && y >= top + nameH && y <= top + nameH + sliderH) {
      return i;
    }
  }
  return -1;
}

static void UpdateDragAt(int x) {
  if (g_dragRow < 0 || g_dragRow >= g_list.count) {
    return;
  }
  int x0 = 0, x1 = 0, cy = 0, top = 0;
  GetRowRects(g_dragRow, &x0, &x1, &cy, &top);
  int pad = Dip(9);
  SetRowValue(g_dragRow, ValueFromX(x, x0 + pad, x1 - pad));
}

static void ShowTrayMenu(int x, int y) {
  HMENU menu = CreatePopupMenu();
  if (!menu) {
    return;
  }
  AppendMenuW(menu, MF_STRING, kCmdExit, L"退出");
  SetForegroundWindow(g_hwnd);
  UINT cmd = TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
                            x, y, 0, g_hwnd, nullptr);
  DestroyMenu(menu);
  PostMessageW(g_hwnd, WM_NULL, 0, 0);
  if (cmd == kCmdExit) {
    HidePopup();
    PostQuitMessage(0);
  }
}

static DWORD WINAPI WorkerProc(LPVOID) {
  HANDLE waits[2] = { g_hQuit, g_hWake };
  for (;;) {
    DWORD r = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
    if (r == WAIT_OBJECT_0) {
      break;
    }
    if (r == WAIT_OBJECT_0 + 1) {
      AcquireSRWLockShared(&g_lock);
      if (g_list.items) {
        ApplyPending(&g_list);
      }
      ReleaseSRWLockShared(&g_lock);
    }
  }
  return 0;
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  if (g_wmTaskbarCreated != 0 && msg == g_wmTaskbarCreated) {
    TrayRefreshIcon();
    TrayAdd();
    return 0;
  }

  switch (msg) {
    case WM_TRAY: {
      UINT ev = LOWORD(lParam);
      if (ev == NIN_SELECT || ev == NIN_KEYSELECT) {
        if (g_visible) {
          HidePopup();
        } else if (g_hideTick == 0 || (GetTickCount() - g_hideTick) >= kDebounceMs) {
          ShowPopup();
        }
      } else if (ev == WM_CONTEXTMENU) {
        int x = GetX(static_cast<LPARAM>(wParam));
        int y = GetY(static_cast<LPARAM>(wParam));
        if (x == 0 && y == 0) {
          POINT pt;
          GetCursorPos(&pt);
          x = pt.x;
          y = pt.y;
        }
        ShowTrayMenu(x, y);
      }
      return 0;
    }

    case WM_ERASEBKGND:
      return 1;

    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC hdc = BeginPaint(hwnd, &ps);
      if (g_visible && hdc) {
        PaintPopup(hdc);
      }
      EndPaint(hwnd, &ps);
      return 0;
    }

    case WM_ACTIVATE:
      if (LOWORD(wParam) == WA_INACTIVE && g_visible) {
        g_hideTick = GetTickCount();
        HidePopup();
      }
      return 0;

    case WM_LBUTTONDOWN: {
      int x = GetX(lParam);
      int y = GetY(lParam);
      int row = HitTestRow(x, y);
      if (row >= 0) {
        g_dragRow = row;
        g_focusRow = row;
        SetCapture(hwnd);
        UpdateDragAt(x);
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    }

    case WM_MOUSEMOVE:
      if (g_dragRow >= 0) {
        UpdateDragAt(GetX(lParam));
      }
      return 0;

    case WM_LBUTTONUP:
      if (g_dragRow >= 0) {
        g_dragRow = -1;
        ReleaseCapture();
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;

    case WM_MOUSEWHEEL: {
      POINT pt = { GetX(lParam), GetY(lParam) };
      ScreenToClient(hwnd, &pt);
      int row = -1;
      if (g_list.count == 1 && g_list.items[0].kind != K_NONE) {
        row = 0;
      } else {
        row = HitTestRow(pt.x, pt.y);
      }
      if (row >= 0) {
        g_focusRow = row;
        g_wheelAcc += GET_WHEEL_DELTA_WPARAM(wParam);
        int steps = g_wheelAcc / WHEEL_DELTA;
        g_wheelAcc -= steps * WHEEL_DELTA;
        if (steps != 0) {
          StepRowValue(row, steps * 5);
        }
      }
      return 0;
    }

    case WM_KEYDOWN:
      switch (wParam) {
        case VK_ESCAPE:
          HidePopup();
          return 0;
        case VK_TAB:
          if (g_list.count > 0) {
            for (int k = 1; k <= g_list.count; ++k) {
              int idx = (g_focusRow + k) % g_list.count;
              if (g_list.items[idx].kind != K_NONE) {
                g_focusRow = idx;
                break;
              }
            }
          }
          return 0;
        case VK_LEFT:
        case VK_DOWN:
          StepRowValue(g_focusRow, -1);
          return 0;
        case VK_RIGHT:
        case VK_UP:
          StepRowValue(g_focusRow, 1);
          return 0;
        case VK_PRIOR:
          StepRowValue(g_focusRow, 10);
          return 0;
        case VK_NEXT:
          StepRowValue(g_focusRow, -10);
          return 0;
      }
      break;

    case WM_SETTINGCHANGE:
      if (lParam != 0 && lstrcmpW(reinterpret_cast<LPCWSTR>(lParam), L"ImmersiveColorSet") == 0) {
        TrayRefreshIcon();
        if (g_visible) {
          LoadTheme();
          InvalidateRect(hwnd, nullptr, FALSE);
        }
      }
      return 0;

    case WM_DISPLAYCHANGE:
      TrayRefreshIcon();
      if (g_visible) {
        HidePopup();
        ShowPopup();
      }
      return 0;
  }

  return DefWindowProcW(hwnd, msg, wParam, lParam);
}

}  // namespace

extern "C" void WINAPI Entry() {
  g_hMutex = CreateMutexW(nullptr, FALSE, L"StarLight.SingleInstance");
  if (!g_hMutex || GetLastError() == ERROR_ALREADY_EXISTS) {
    if (g_hMutex) CloseHandle(g_hMutex);
    ExitProcess(0);
  }

  HMODULE hUser32 = GetModuleHandleW(L"user32.dll");
  if (hUser32) {
    g_pSetDpiCtx = reinterpret_cast<PFN_SetDpiCtx>(
        reinterpret_cast<void*>(GetProcAddress(hUser32, "SetProcessDpiAwarenessContext")));
    g_pGetSMForDpi = reinterpret_cast<PFN_GetSMForDpi>(
        reinterpret_cast<void*>(GetProcAddress(hUser32, "GetSystemMetricsForDpi")));
    g_pSPIForDpi = reinterpret_cast<PFN_SPIForDpi>(
        reinterpret_cast<void*>(GetProcAddress(hUser32, "SystemParametersInfoForDpi")));
  }

  BOOL dpiOk = FALSE;
  if (g_pSetDpiCtx) {
    dpiOk = g_pSetDpiCtx(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (!dpiOk) {
      dpiOk = g_pSetDpiCtx(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE);
    }
  }
  if (!dpiOk) {
    SetProcessDpiAwareness(PROCESS_PER_MONITOR_DPI_AWARE);
  }

  HINSTANCE hInst = GetModuleHandleW(nullptr);
  WNDCLASSEXW wc;
  ZeroMemory(&wc, sizeof(wc));
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = WndProc;
  wc.hInstance = hInst;
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.lpszClassName = L"StarLightPopup";
  if (!RegisterClassExW(&wc)) {
    CloseHandle(g_hMutex);
    ExitProcess(1);
  }

  g_hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
                           wc.lpszClassName,
                           L"StarLight",
                           WS_POPUP,
                           0, 0, 1, 1,
                           nullptr, nullptr, hInst, nullptr);
  if (!g_hwnd) {
    CloseHandle(g_hMutex);
    ExitProcess(1);
  }

  DWORD cornerPref = DWMWCP_ROUND;
  g_drawBorder = FAILED(DwmSetWindowAttribute(g_hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &cornerPref, sizeof(cornerPref)));

  g_wmTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

  g_hWake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  g_hQuit = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!g_hWake || !g_hQuit) {
    if (g_hWake) CloseHandle(g_hWake);
    if (g_hQuit) CloseHandle(g_hQuit);
    DestroyWindow(g_hwnd);
    CloseHandle(g_hMutex);
    ExitProcess(1);
  }

  TrayAdd();

  g_hWorker = CreateThread(nullptr, 65536, WorkerProc, nullptr,
                           STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);

  SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));

  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }

  TrayDelete();
  HidePopup();

  if (g_hWorker) {
    SetEvent(g_hQuit);
    WaitForSingleObject(g_hWorker, 3000);
    CloseHandle(g_hWorker);
  }
  CloseHandle(g_hWake);
  CloseHandle(g_hQuit);
  DestroyWindow(g_hwnd);
  CloseHandle(g_hMutex);
  ExitProcess(0);
}
