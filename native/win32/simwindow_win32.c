// dev.apksim.SimWindow native Win32 host window backend (libsimwindow.dll).
// Renders Skia/HWUI BGRA frames directly into a classic Win32 window via GDI DIBSection + StretchDIBits,
// with Win32 menus, mouse/touch/pinch/wheel/keyboard input, system bars, clipboard sync, file picker,
// DWM vsync timing, and zero non-system DLL dependencies.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>
#include <commdlg.h>
#include <shellapi.h>
#include <dwmapi.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <jni.h>

// Must match SimWindow.java event constants
enum {
  EV_DOWN = 0,
  EV_UP = 1,
  EV_MOVE = 2,
  EV_WHEEL = 3,
  EV_BACK = 4,
  EV_CLOSE = 5,
  EV_CHAR = 6,
  EV_KEY = 7,
  EV_COMMAND = 8,
  EV_TOUCH2_CENTRE = 9,
  EV_TOUCH2_DOWN = 10,
  EV_TOUCH2_MOVE = 11,
  EV_TOUCH2_UP = 12,
  EV_RESIZE = 13,
  EV_CANCEL = 14,
  EV_ROTARY = 15,
};

// Window launch/display modes (SimWindow.java MODES)
enum {
  WIN_FRONT = 0,
  WIN_NOFOCUS = 1,
  WIN_BACKGROUND = 2,
  WIN_MINIMIZED = 3,
  WIN_HIDDEN = 4,
  WIN_CANVAS = 5,
};

// Custom messages posted to the Win32 UI thread
#define WM_APP_PRESENT     (WM_APP + 1)
#define WM_APP_RESIZE      (WM_APP + 2)
#define WM_APP_TITLE       (WM_APP + 3)
#define WM_APP_MODE        (WM_APP + 4)
#define WM_APP_FLOAT       (WM_APP + 5)
#define WM_APP_ZOOM        (WM_APP + 6)
#define WM_APP_CLOSE_WIN   (WM_APP + 7)
#define WM_APP_MENU_STATE  (WM_APP + 8)
#define WM_APP_INVALIDATE  (WM_APP + 9)

// Menu command ID base (DeviceControls.MENU tag = id - IDM_TAG_BASE)
#define IDM_TAG_BASE   1000
#define IDM_ZOOM_ACTUAL 2001
#define IDM_ZOOM_FIT    2002
#define IDM_ZOOM_IN     2003
#define IDM_ZOOM_OUT    2004
#define IDM_FLOAT_TOP   2005
#define IDM_FILE_EXIT   2006
#define IDM_SKIN_BASE   2200

// ---------------------------------------------------------------- timing
static LARGE_INTEGER g_qpc_freq;

static uint64_t now_nanos(void) {
  LARGE_INTEGER c;
  QueryPerformanceCounter(&c);
  if (g_qpc_freq.QuadPart == 0) QueryPerformanceFrequency(&g_qpc_freq);
  return (uint64_t)((c.QuadPart * 1000000000ULL) / (uint64_t)g_qpc_freq.QuadPart);
}

// ---------------------------------------------------------------- input queue
#define QUEUE_SIZE 4096
typedef struct {
  int type;
  float x, y, v;
  uint64_t nanos;
} SimEvent;

static SimEvent g_queue[QUEUE_SIZE];
static int g_qhead = 0, g_qtail = 0;
static int g_mouse_down = 0, g_pair_down = 0;
static long long g_qseq = 0;
static CRITICAL_SECTION g_qlock;
static CONDITION_VARIABLE g_qcond;
static volatile LONG g_sync_init = 0;

static void ensure_sync(void) {
  if (InterlockedCompareExchange(&g_sync_init, 1, 0) == 0) {
    QueryPerformanceFrequency(&g_qpc_freq);
    InitializeCriticalSection(&g_qlock);
    InitializeConditionVariable(&g_qcond);
    InterlockedExchange(&g_sync_init, 2);
  } else {
    while (InterlockedCompareExchange(&g_sync_init, 2, 2) != 2) Sleep(0);
  }
}

static void post_event(int type, float x, float y, float v) {
  ensure_sync();
  EnterCriticalSection(&g_qlock);
  if (type == EV_RESIZE) {
    for (int i = g_qhead; i != g_qtail; i = (i + 1) % QUEUE_SIZE) {
      if (g_queue[i].type == EV_RESIZE) {
        g_queue[i].x = x;
        g_queue[i].y = y;
        if (v != 0.0f) g_queue[i].v = v;
        g_qseq++;
        WakeAllConditionVariable(&g_qcond);
        LeaveCriticalSection(&g_qlock);
        return;
      }
    }
  }
  int room = QUEUE_SIZE - 1 - (g_qtail + QUEUE_SIZE - g_qhead) % QUEUE_SIZE;
  int owed = g_mouse_down + g_pair_down;
  int press = (type == EV_DOWN || type == EV_TOUCH2_DOWN);
  int release = (type == EV_UP && g_mouse_down) || (type == EV_TOUCH2_UP && g_pair_down);
  int crowded = room <= owed;
  int prev = (g_qtail + QUEUE_SIZE - 1) % QUEUE_SIZE;
  int next = (g_qtail + 1) % QUEUE_SIZE;
  uint64_t ts = now_nanos();
  if (crowded && (type == EV_MOVE || type == EV_TOUCH2_MOVE) && g_qhead != g_qtail && g_queue[prev].type == type) {
    g_queue[prev] = (SimEvent){type, x, y, v, ts};
  } else if (room <= 3 && type == EV_WHEEL && g_qhead != g_qtail && g_queue[prev].type == EV_WHEEL &&
             g_queue[prev].x == x && g_queue[prev].y == y && (g_queue[prev].v > 0) == (v > 0)) {
    g_queue[prev].v += v;
  } else if (release || room > owed + press) {
    if (type == EV_DOWN || type == EV_UP) g_mouse_down = (type == EV_DOWN);
    if (type == EV_TOUCH2_DOWN || type == EV_TOUCH2_UP) g_pair_down = (type == EV_TOUCH2_DOWN);
    g_queue[g_qtail] = (SimEvent){type, x, y, v, ts};
    g_qtail = next;
  }
  g_qseq++;
  WakeAllConditionVariable(&g_qcond);
  LeaveCriticalSection(&g_qlock);
}

// ---------------------------------------------------------------- window & framebuffer state
static CRITICAL_SECTION g_fblock;
static volatile LONG g_fb_init = 0;

static void ensure_fblock(void) {
  if (InterlockedCompareExchange(&g_fb_init, 1, 0) == 0) {
    InitializeCriticalSection(&g_fblock);
    InterlockedExchange(&g_fb_init, 2);
  } else {
    while (InterlockedCompareExchange(&g_fb_init, 2, 2) != 2) Sleep(0);
  }
}

static HWND g_hwnd = NULL;
static HMENU g_menubar = NULL;
static HMENU g_skin_menu = NULL;
static HANDLE g_ui_thread = NULL;
static HANDLE g_ready_event = NULL;

static int g_dev_w = 1080, g_dev_h = 2400;
static float g_dev_scale = 2.625f;
static float g_zoom = 1.0f;
static int g_open_x = CW_USEDEFAULT, g_open_y = CW_USEDEFAULT;
static int g_has_origin = 0;
static int g_float_on_top = 0;
static int g_open_fixed = 0;
static volatile int g_close_hides = 0;
static int g_win_mode = WIN_FRONT;
static int g_in_size_move = 0;
static wchar_t g_title[512] = L"apksim";

// Framebuffer (BGRA 32bpp top-down)
static uint8_t *g_fb = NULL;
static int g_fb_w = 0, g_fb_h = 0;
static long long g_commits = 0;

// System bars overlay state
static int g_bar_status_px = 0, g_bar_nav_px = 0;
static int g_bar_dark_status = 0, g_bar_dark_handle = 0, g_bar_nav_buttons = 0;
static int g_bar_cutout_l = 0, g_bar_cutout_r = 0;

// Cursor / tap spot overlay
static float g_cursor_x = 0, g_cursor_y = 0;
static int g_cursor_pressed = 0, g_cursor_visible = 0;

// Notification banner
static wchar_t g_banner_title[256] = {0};
static wchar_t g_banner_text[512] = {0};
static int g_banner_visible = 0;

// Soft keyboard overlay height (device pixels)
static int g_kbd_px = 0;

// Clipboard / takeText / ask / pickFiles state
static volatile int g_ask_answer = -1;
static wchar_t *g_pick_result = NULL;
static volatile int g_pick_done = 0;
static wchar_t *g_take_text = NULL;

// Two-finger Ctrl+Drag pinch state
static int g_pinch_active = 0;
static float g_pinch_cx = 0, g_pinch_cy = 0;

// Vsync stats
static long long g_vsync_period_ns = 16666667LL; // 60 Hz default

// ---------------------------------------------------------------- UTF-8 <-> UTF-16 helpers
static wchar_t *utf8_to_wide(const char *s) {
  if (!s) return NULL;
  int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
  if (n <= 0) return NULL;
  wchar_t *w = (wchar_t *)malloc((size_t)n * sizeof(wchar_t));
  if (w) MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
  return w;
}

static char *wide_to_utf8(const wchar_t *w) {
  if (!w) return NULL;
  int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
  if (n <= 0) return NULL;
  char *s = (char *)malloc((size_t)n);
  if (s) WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL);
  return s;
}

static wchar_t *jstring_to_wide(JNIEnv *env, jstring js) {
  if (!js) return NULL;
  const char *u = (*env)->GetStringUTFChars(env, js, NULL);
  if (!u) return NULL;
  wchar_t *w = utf8_to_wide(u);
  (*env)->ReleaseStringUTFChars(env, js, u);
  return w;
}

static jstring wide_to_jstring(JNIEnv *env, const wchar_t *w) {
  if (!w) return NULL;
  char *u = wide_to_utf8(w);
  if (!u) return NULL;
  jstring js = (*env)->NewStringUTF(env, u);
  free(u);
  return js;
}

// ---------------------------------------------------------------- Clipboard helpers
static wchar_t *read_clipboard_wide(void) {
  if (!OpenClipboard(g_hwnd)) return NULL;
  HANDLE h = GetClipboardData(CF_UNICODETEXT);
  wchar_t *out = NULL;
  if (h) {
    const wchar_t *src = (const wchar_t *)GlobalLock(h);
    if (src) {
      out = _wcsdup(src);
      GlobalUnlock(h);
    }
  }
  CloseClipboard();
  return out;
}

static int paste_clipboard(void) {
  wchar_t *text = read_clipboard_wide();
  if (!text) return 0;
  int n = 0;
  for (size_t i = 0; text[i]; i++) {
    wchar_t ch = text[i];
    if (ch == L'\n' || ch == L'\r') continue;
    post_event(EV_CHAR, 0.0f, 1.0f /* PASTED */, (float)(uint16_t)ch);
    n++;
  }
  free(text);
  return n;
}

// ---------------------------------------------------------------- Window sizing helpers
static void desired_client_size(int *out_w, int *out_h) {
  float base_w = g_dev_w / (g_dev_scale > 0.1f ? g_dev_scale : 1.0f);
  float base_h = g_dev_h / (g_dev_scale > 0.1f ? g_dev_scale : 1.0f);
  RECT wa;
  SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
  int max_w = (wa.right - wa.left) - 40;
  int max_h = (wa.bottom - wa.top) - 90;
  if (max_w < 240) max_w = 800;
  if (max_h < 320) max_h = 700;

  float w = base_w * g_zoom;
  float h = base_h * g_zoom;
  if (w > max_w || h > max_h) {
    float k = (float)max_w / w;
    float kh = (float)max_h / h;
    if (kh < k) k = kh;
    w *= k;
    h *= k;
  }
  int iw = (int)(w + 0.5f);
  int ih = (int)(h + 0.5f);
  if (iw < 160) iw = 160;
  if (ih < 160) ih = 160;
  *out_w = iw;
  *out_h = ih;
}

static void resize_window_to_client(HWND hwnd, int cw, int ch) {
  DWORD style = (DWORD)GetWindowLongPtrW(hwnd, GWL_STYLE);
  DWORD ex = (DWORD)GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
  RECT r = {0, 0, cw, ch};
  AdjustWindowRectEx(&r, style, g_menubar != NULL, ex);
  SetWindowPos(hwnd, NULL, 0, 0, r.right - r.left, r.bottom - r.top,
               SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}

static void client_to_device(HWND hwnd, int cx, int cy, float *dx, float *dy) {
  RECT rc;
  GetClientRect(hwnd, &rc);
  int cw = rc.right - rc.left;
  int ch = rc.bottom - rc.top;
  if (cw <= 0) cw = 1;
  if (ch <= 0) ch = 1;
  *dx = ((float)cx / (float)cw) * (float)g_dev_w;
  *dy = ((float)cy / (float)ch) * (float)g_dev_h;
}

// ---------------------------------------------------------------- Android KeyCode mapping
static int vk_to_android_keycode(WPARAM vk) {
  switch (vk) {
    case VK_BACK:   return 67;  // KEYCODE_DEL
    case VK_DELETE: return 112; // KEYCODE_FORWARD_DEL
    case VK_RETURN: return 66;  // KEYCODE_ENTER
    case VK_TAB:    return 61;  // KEYCODE_TAB
    case VK_SPACE:  return 62;  // KEYCODE_SPACE
    case VK_UP:     return 19;  // KEYCODE_DPAD_UP
    case VK_DOWN:   return 20;  // KEYCODE_DPAD_DOWN
    case VK_LEFT:   return 21;  // KEYCODE_DPAD_LEFT
    case VK_RIGHT:  return 22;  // KEYCODE_DPAD_RIGHT
    case VK_HOME:   return 122; // KEYCODE_MOVE_HOME
    case VK_END:    return 123; // KEYCODE_MOVE_END
    case VK_PRIOR:  return 92;  // KEYCODE_PAGE_UP
    case VK_NEXT:   return 93;  // KEYCODE_PAGE_DOWN
    case VK_ESCAPE: return 4;   // KEYCODE_BACK
    default:        return 0;
  }
}

// ---------------------------------------------------------------- Win32 Menu Construction
static HMENU build_menus(void) {
  HMENU bar = CreateMenu();

  HMENU m_file = CreatePopupMenu();
  AppendMenuW(m_file, MF_STRING, IDM_TAG_BASE + 1, L"&Screenshot\tCtrl+S");
  AppendMenuW(m_file, MF_STRING, IDM_TAG_BASE + 3, L"&Reveal Screenshots Folder");
  AppendMenuW(m_file, MF_SEPARATOR, 0, NULL);
  AppendMenuW(m_file, MF_STRING, IDM_FILE_EXIT, L"E&xit\tAlt+F4");
  AppendMenuW(bar, MF_POPUP, (UINT_PTR)m_file, L"&File");

  HMENU m_dev = CreatePopupMenu();
  AppendMenuW(m_dev, MF_STRING, IDM_TAG_BASE + 17, L"&Back\tEsc");
  AppendMenuW(m_dev, MF_STRING, IDM_TAG_BASE + 4,  L"&Home");
  AppendMenuW(m_dev, MF_STRING, IDM_TAG_BASE + 5,  L"&Lock / Wake");
  AppendMenuW(m_dev, MF_SEPARATOR, 0, NULL);
  AppendMenuW(m_dev, MF_STRING, IDM_TAG_BASE + 6,  L"Rotate &Left");
  AppendMenuW(m_dev, MF_STRING, IDM_TAG_BASE + 7,  L"Rotate &Right");
  AppendMenuW(m_dev, MF_STRING, IDM_TAG_BASE + 8,  L"Toggle &Dark / Light Theme");
  AppendMenuW(m_dev, MF_SEPARATOR, 0, NULL);

  HMENU m_type = CreatePopupMenu();
  AppendMenuW(m_type, MF_STRING, IDM_TAG_BASE + 31, L"Phone");
  AppendMenuW(m_type, MF_STRING, IDM_TAG_BASE + 32, L"Foldable");
  AppendMenuW(m_type, MF_STRING, IDM_TAG_BASE + 33, L"Tablet");
  AppendMenuW(m_type, MF_STRING, IDM_TAG_BASE + 34, L"Desktop");
  AppendMenuW(m_type, MF_STRING, IDM_TAG_BASE + 35, L"TV");
  AppendMenuW(m_type, MF_SEPARATOR, 0, NULL);
  AppendMenuW(m_type, MF_STRING, IDM_TAG_BASE + 47, L"Pixel 10 Pro Fold");
  AppendMenuW(m_type, MF_STRING, IDM_TAG_BASE + 51, L"Galaxy S25");
  AppendMenuW(m_type, MF_STRING, IDM_TAG_BASE + 53, L"Galaxy S25 Ultra");
  AppendMenuW(m_type, MF_STRING, IDM_TAG_BASE + 55, L"Galaxy Z Fold7");
  AppendMenuW(m_dev, MF_POPUP, (UINT_PTR)m_type, L"Device &Profile");

  g_skin_menu = CreatePopupMenu();
  AppendMenuW(g_skin_menu, MF_STRING | MF_CHECKED, IDM_SKIN_BASE, L"None");
  AppendMenuW(m_dev, MF_POPUP, (UINT_PTR)g_skin_menu, L"&Skin");

  AppendMenuW(m_dev, MF_STRING, IDM_TAG_BASE + 48, L"&Fold / Unfold");
  AppendMenuW(bar, MF_POPUP, (UINT_PTR)m_dev, L"&Device");

  HMENU m_view = CreatePopupMenu();
  AppendMenuW(m_view, MF_STRING, IDM_ZOOM_ACTUAL, L"&Actual Size\tCtrl+0");
  AppendMenuW(m_view, MF_STRING, IDM_ZOOM_FIT,    L"&Fit to Screen");
  AppendMenuW(m_view, MF_STRING, IDM_ZOOM_IN,     L"Zoom &In\tCtrl++");
  AppendMenuW(m_view, MF_STRING, IDM_ZOOM_OUT,    L"Zoom &Out\tCtrl+-");
  AppendMenuW(m_view, MF_SEPARATOR, 0, NULL);
  AppendMenuW(m_view, MF_STRING, IDM_FLOAT_TOP,   L"Float on &Top");
  AppendMenuW(m_view, MF_SEPARATOR, 0, NULL);
  AppendMenuW(m_view, MF_STRING, IDM_TAG_BASE + 40, L"Status Bar");
  AppendMenuW(m_view, MF_STRING, IDM_TAG_BASE + 41, L"Navigation Bar");
  AppendMenuW(m_view, MF_STRING, IDM_TAG_BASE + 28, L"Show &Layout Bounds");
  AppendMenuW(m_view, MF_STRING, IDM_TAG_BASE + 58, L"Show &Taps");
  AppendMenuW(m_view, MF_STRING, IDM_TAG_BASE + 12, L"Slow Animations (10x)");
  AppendMenuW(bar, MF_POPUP, (UINT_PTR)m_view, L"&View");

  HMENU m_feat = CreatePopupMenu();
  AppendMenuW(m_feat, MF_STRING, IDM_TAG_BASE + 15, L"Volume &Up");
  AppendMenuW(m_feat, MF_STRING, IDM_TAG_BASE + 16, L"Volume &Down");
  AppendMenuW(m_feat, MF_STRING, IDM_TAG_BASE + 30, L"Soft &Keyboard");
  AppendMenuW(m_feat, MF_SEPARATOR, 0, NULL);
  AppendMenuW(m_feat, MF_STRING, IDM_TAG_BASE + 25, L"Biometrics Enrolled");
  AppendMenuW(m_feat, MF_STRING, IDM_TAG_BASE + 26, L"Biometrics &Match");
  AppendMenuW(m_feat, MF_STRING, IDM_TAG_BASE + 27, L"Biometrics &No Match");
  AppendMenuW(m_feat, MF_SEPARATOR, 0, NULL);
  AppendMenuW(m_feat, MF_STRING, IDM_TAG_BASE + 49, L"Wi-Fi");
  AppendMenuW(m_feat, MF_STRING, IDM_TAG_BASE + 50, L"Cellular");
  AppendMenuW(m_feat, MF_STRING, IDM_TAG_BASE + 36, L"Network Online");
  AppendMenuW(m_feat, MF_STRING, IDM_TAG_BASE + 37, L"Network Offline");
  AppendMenuW(m_feat, MF_STRING, IDM_TAG_BASE + 38, L"Network 3G");
  AppendMenuW(m_feat, MF_STRING, IDM_TAG_BASE + 39, L"Network Lossy");
  AppendMenuW(m_feat, MF_SEPARATOR, 0, NULL);
  AppendMenuW(m_feat, MF_STRING, IDM_TAG_BASE + 9,  L"Font Size &Larger");
  AppendMenuW(m_feat, MF_STRING, IDM_TAG_BASE + 10, L"Font Size &Smaller");
  AppendMenuW(m_feat, MF_STRING, IDM_TAG_BASE + 11, L"Font Size &Default");
  AppendMenuW(bar, MF_POPUP, (UINT_PTR)m_feat, L"F&eatures");

  return bar;
}

// ---------------------------------------------------------------- Painting
static int fb_row_is_light(int y) {
  int light = 0;
  ensure_fblock();
  EnterCriticalSection(&g_fblock);
  if (g_fb && g_fb_w > 0 && g_fb_h > 0) {
    if (y < 0) y = 0;
    if (y >= g_fb_h) y = g_fb_h - 1;
    const uint8_t *p = g_fb + ((size_t)y * (size_t)g_fb_w + (size_t)(g_fb_w / 2)) * 4;
    int luma = (p[2] * 299 + p[1] * 587 + p[0] * 114) / 1000;
    light = (luma >= 140);
  }
  LeaveCriticalSection(&g_fblock);
  return light;
}

static void paint_overlays(HDC hdc, int cw, int ch) {
  if (g_dev_w <= 0 || g_dev_h <= 0) return;
  float sx = (float)cw / (float)g_dev_w;
  float sy = (float)ch / (float)g_dev_h;

  // Status bar overlay (clock + signal indicator)
  if (g_bar_status_px > 0) {
    int sh = (int)(g_bar_status_px * sy + 0.5f);
    if (sh >= 10) {
      SYSTEMTIME st;
      GetLocalTime(&st);
      wchar_t clock_str[16];
      _snwprintf(clock_str, 16, L"%02d:%02d", st.wHour, st.wMinute);
      int dark_icons = g_bar_dark_status || fb_row_is_light(4);
      SetBkMode(hdc, TRANSPARENT);
      SetTextColor(hdc, dark_icons ? RGB(28, 28, 32) : RGB(245, 245, 248));
      HFONT hf = CreateFontW(-(int)(sh * 0.55f), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
      HGDIOBJ oldf = SelectObject(hdc, hf);
      RECT tr = {(int)(14 * sx) + (int)(g_bar_cutout_l * sx), 0, cw / 2, sh};
      DrawTextW(hdc, clock_str, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
      RECT rr = {cw / 2, 0, cw - (int)(14 * sx) - (int)(g_bar_cutout_r * sx), sh};
      DrawTextW(hdc, L"Wi-Fi  100%", -1, &rr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
      SelectObject(hdc, oldf);
      DeleteObject(hf);
    }
  }

  // Gesture handle / navigation bar overlay
  if (g_bar_nav_px > 0) {
    int nh = (int)(g_bar_nav_px * sy + 0.5f);
    if (nh >= 6) {
      int pill_w = cw / 3;
      if (pill_w < 48) pill_w = 48;
      int pill_h = 4;
      int px = (cw - pill_w) / 2;
      int py = ch - (nh / 2) - (pill_h / 2);
      int dark_handle = g_bar_dark_handle || fb_row_is_light(g_fb_h - 4);
      HBRUSH br = CreateSolidBrush(dark_handle ? RGB(40, 40, 46) : RGB(230, 230, 236));
      HPEN pn = CreatePen(PS_NULL, 0, 0);
      HGDIOBJ ob = SelectObject(hdc, br);
      HGDIOBJ op = SelectObject(hdc, pn);
      RoundRect(hdc, px, py, px + pill_w, py + pill_h, pill_h, pill_h);
      SelectObject(hdc, ob);
      SelectObject(hdc, op);
      DeleteObject(br);
      DeleteObject(pn);
    }
  }

  // Notification banner
  if (g_banner_visible && (g_banner_title[0] || g_banner_text[0])) {
    RECT br = {12, 12, cw - 12, 72};
    HBRUSH bg = CreateSolidBrush(RGB(32, 34, 40));
    HPEN pn = CreatePen(PS_SOLID, 1, RGB(80, 86, 98));
    HGDIOBJ ob = SelectObject(hdc, bg);
    HGDIOBJ op = SelectObject(hdc, pn);
    RoundRect(hdc, br.left, br.top, br.right, br.bottom, 12, 12);
    SelectObject(hdc, ob);
    SelectObject(hdc, op);
    DeleteObject(bg);
    DeleteObject(pn);
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, RGB(255, 255, 255));
    RECT t1 = {br.left + 12, br.top + 8, br.right - 12, br.top + 30};
    DrawTextW(hdc, g_banner_title, -1, &t1, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
    SetTextColor(hdc, RGB(200, 204, 212));
    RECT t2 = {br.left + 12, br.top + 32, br.right - 12, br.bottom - 8};
    DrawTextW(hdc, g_banner_text, -1, &t2, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
  }

  // Cursor / tap indicator
  if (g_cursor_visible) {
    int cx = (int)(g_cursor_x * sx);
    int cy = (int)(g_cursor_y * sy);
    int r = g_cursor_pressed ? 11 : 8;
    HPEN pn = CreatePen(PS_SOLID, 2, g_cursor_pressed ? RGB(66, 133, 244) : RGB(220, 220, 220));
    HGDIOBJ ob = SelectObject(hdc, GetStockObject(HOLLOW_BRUSH));
    HGDIOBJ op = SelectObject(hdc, pn);
    Ellipse(hdc, cx - r, cy - r, cx + r, cy + r);
    SelectObject(hdc, ob);
    SelectObject(hdc, op);
    DeleteObject(pn);
  }
}

static void handle_paint(HWND hwnd) {
  PAINTSTRUCT ps;
  HDC hdc = BeginPaint(hwnd, &ps);
  RECT rc;
  GetClientRect(hwnd, &rc);
  int cw = rc.right - rc.left;
  int ch = rc.bottom - rc.top;

  ensure_fblock();
  EnterCriticalSection(&g_fblock);
  if (g_fb && g_fb_w > 0 && g_fb_h > 0 && cw > 0 && ch > 0) {
    BITMAPINFO bmi;
    memset(&bmi, 0, sizeof(bmi));
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = g_fb_w;
    bmi.bmiHeader.biHeight = -g_fb_h; // top-down DIB
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    SetStretchBltMode(hdc, HALFTONE);
    SetBrushOrgEx(hdc, 0, 0, NULL);
    StretchDIBits(hdc, 0, 0, cw, ch, 0, 0, g_fb_w, g_fb_h, g_fb, &bmi, DIB_RGB_COLORS, SRCCOPY);
  } else {
    HBRUSH bg = CreateSolidBrush(RGB(18, 18, 22));
    FillRect(hdc, &rc, bg);
    DeleteObject(bg);
  }
  LeaveCriticalSection(&g_fblock);

  paint_overlays(hdc, cw, ch);
  EndPaint(hwnd, &ps);
}

// ---------------------------------------------------------------- Window Procedure
static LRESULT CALLBACK sim_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_ERASEBKGND:
      return 1;
    case WM_PAINT:
      handle_paint(hwnd);
      return 0;
    case WM_APP_PRESENT:
    case WM_APP_INVALIDATE:
      InvalidateRect(hwnd, NULL, FALSE);
      return 0;
    case WM_APP_TITLE:
      SetWindowTextW(hwnd, g_title);
      return 0;
    case WM_APP_RESIZE: {
      int cw = 0, ch = 0;
      desired_client_size(&cw, &ch);
      resize_window_to_client(hwnd, cw, ch);
      InvalidateRect(hwnd, NULL, FALSE);
      return 0;
    }
    case WM_APP_ZOOM: {
      int how = (int)wp;
      if (how == 0) g_zoom = 1.0f;
      else if (how == 1) g_zoom = 2.0f; // desired_client_size clamps to work area
      else if (how == 2) g_zoom = g_zoom * 1.15f;
      else if (how == 3) g_zoom = g_zoom / 1.15f;
      if (g_zoom < 0.25f) g_zoom = 0.25f;
      if (g_zoom > 4.0f) g_zoom = 4.0f;
      int cw = 0, ch = 0;
      desired_client_size(&cw, &ch);
      resize_window_to_client(hwnd, cw, ch);
      InvalidateRect(hwnd, NULL, FALSE);
      return 0;
    }
    case WM_APP_FLOAT: {
      int on = (int)wp;
      g_float_on_top = (on < 0) ? !g_float_on_top : (on != 0);
      SetWindowPos(hwnd, g_float_on_top ? HWND_TOPMOST : HWND_NOTOPMOST,
                   0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
      if (g_menubar) {
        CheckMenuItem(g_menubar, IDM_FLOAT_TOP, MF_BYCOMMAND | (g_float_on_top ? MF_CHECKED : MF_UNCHECKED));
      }
      return 0;
    }
    case WM_APP_MODE: {
      int mode = (int)wp;
      g_win_mode = mode;
      if (mode == WIN_FRONT || mode == WIN_CANVAS) {
        ShowWindow(hwnd, SW_SHOWNORMAL);
        SetForegroundWindow(hwnd);
      } else if (mode == WIN_NOFOCUS) {
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
      } else if (mode == WIN_BACKGROUND) {
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        SetWindowPos(hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
      } else if (mode == WIN_MINIMIZED) {
        ShowWindow(hwnd, SW_SHOWMINNOACTIVE);
      } else if (mode == WIN_HIDDEN) {
        ShowWindow(hwnd, SW_HIDE);
      }
      return 0;
    }
    case WM_APP_MENU_STATE: {
      if (g_menubar) {
        int tag = (int)wp;
        int on = (int)lp;
        UINT id = (tag >= 200) ? (UINT)(IDM_SKIN_BASE + (tag - 200)) : (UINT)(IDM_TAG_BASE + tag);
        CheckMenuItem(g_menubar, id, MF_BYCOMMAND | (on ? MF_CHECKED : MF_UNCHECKED));
      }
      return 0;
    }
    case WM_APP_CLOSE_WIN:
      if (g_close_hides) {
        ShowWindow(hwnd, SW_HIDE);
        g_win_mode = WIN_HIDDEN;
      } else {
        post_event(EV_CLOSE, 0, 0, 0);
      }
      return 0;

    case WM_CLOSE:
      if (g_close_hides) {
        ShowWindow(hwnd, SW_HIDE);
        g_win_mode = WIN_HIDDEN;
      } else {
        post_event(EV_CLOSE, 0, 0, 0);
      }
      return 0;

    case WM_COMMAND: {
      UINT id = LOWORD(wp);
      if (id == IDM_FILE_EXIT) {
        post_event(EV_CLOSE, 0, 0, 0);
      } else if (id == IDM_ZOOM_ACTUAL) {
        PostMessageW(hwnd, WM_APP_ZOOM, 0, 0);
      } else if (id == IDM_ZOOM_FIT) {
        PostMessageW(hwnd, WM_APP_ZOOM, 1, 0);
      } else if (id == IDM_ZOOM_IN) {
        PostMessageW(hwnd, WM_APP_ZOOM, 2, 0);
      } else if (id == IDM_ZOOM_OUT) {
        PostMessageW(hwnd, WM_APP_ZOOM, 3, 0);
      } else if (id == IDM_FLOAT_TOP) {
        PostMessageW(hwnd, WM_APP_FLOAT, (WPARAM)-1, 0);
      } else if (id >= IDM_SKIN_BASE && id < IDM_SKIN_BASE + 100) {
        post_event(EV_COMMAND, (float)(200 + (int)(id - IDM_SKIN_BASE)), 0, 0);
      } else if (id >= IDM_TAG_BASE && id < IDM_TAG_BASE + 200) {
        post_event(EV_COMMAND, (float)(int)(id - IDM_TAG_BASE), 0, 0);
      }
      return 0;
    }

    case WM_ENTERSIZEMOVE:
      g_in_size_move = 1;
      return 0;
    case WM_EXITSIZEMOVE:
      g_in_size_move = 0;
      if (!g_open_fixed) {
        RECT rc;
        GetClientRect(hwnd, &rc);
        float nw = (rc.right - rc.left) * g_dev_scale / (g_zoom > 0.1f ? g_zoom : 1.0f);
        float nh = (rc.bottom - rc.top) * g_dev_scale / (g_zoom > 0.1f ? g_zoom : 1.0f);
        if (nw >= 100 && nh >= 100) post_event(EV_RESIZE, nw, nh, 1.0f);
      }
      return 0;
    case WM_SIZE:
      if (g_in_size_move && !g_open_fixed && wp != SIZE_MINIMIZED) {
        int cw = LOWORD(lp), ch = HIWORD(lp);
        float nw = cw * g_dev_scale / (g_zoom > 0.1f ? g_zoom : 1.0f);
        float nh = ch * g_dev_scale / (g_zoom > 0.1f ? g_zoom : 1.0f);
        if (nw >= 100 && nh >= 100) post_event(EV_RESIZE, nw, nh, 0.0f);
      }
      InvalidateRect(hwnd, NULL, FALSE);
      return 0;

    case WM_LBUTTONDOWN: {
      SetCapture(hwnd);
      float dx, dy;
      client_to_device(hwnd, GET_X_LPARAM(lp), GET_Y_LPARAM(lp), &dx, &dy);
      if (GetKeyState(VK_CONTROL) & 0x8000) {
        g_pinch_active = 1;
        g_pinch_cx = (float)g_dev_w * 0.5f;
        g_pinch_cy = (float)g_dev_h * 0.5f;
        post_event(EV_TOUCH2_CENTRE, g_pinch_cx, g_pinch_cy, 0.0f);
        post_event(EV_TOUCH2_DOWN, dx, dy, 0.0f);
      } else {
        post_event(EV_DOWN, dx, dy, 0.0f);
      }
      return 0;
    }
    case WM_MOUSEMOVE: {
      if (wp & MK_LBUTTON) {
        float dx, dy;
        client_to_device(hwnd, GET_X_LPARAM(lp), GET_Y_LPARAM(lp), &dx, &dy);
        post_event(g_pinch_active ? EV_TOUCH2_MOVE : EV_MOVE, dx, dy, 0.0f);
      }
      return 0;
    }
    case WM_LBUTTONUP: {
      ReleaseCapture();
      float dx, dy;
      client_to_device(hwnd, GET_X_LPARAM(lp), GET_Y_LPARAM(lp), &dx, &dy);
      if (g_pinch_active) {
        g_pinch_active = 0;
        post_event(EV_TOUCH2_UP, dx, dy, 0.0f);
      } else {
        post_event(EV_UP, dx, dy, 0.0f);
      }
      return 0;
    }
    case WM_RBUTTONUP:
      post_event(EV_BACK, 0, 0, 0);
      return 0;

    case WM_MOUSEWHEEL: {
      POINT pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
      ScreenToClient(hwnd, &pt);
      float dx, dy;
      client_to_device(hwnd, pt.x, pt.y, &dx, &dy);
      float delta = (float)GET_WHEEL_DELTA_WPARAM(wp) / (float)WHEEL_DELTA;
      post_event(EV_WHEEL, dx, dy, delta * 3.0f);
      return 0;
    }

    case WM_KEYDOWN: {
      int ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
      if (ctrl) {
        if (wp == 'V') { paste_clipboard(); return 0; }
        if (wp == 'S') { post_event(EV_COMMAND, 1.0f, 0, 0); return 0; }
        if (wp == '0') { PostMessageW(hwnd, WM_APP_ZOOM, 0, 0); return 0; }
        if (wp == VK_OEM_PLUS || wp == VK_ADD) { PostMessageW(hwnd, WM_APP_ZOOM, 2, 0); return 0; }
        if (wp == VK_OEM_MINUS || wp == VK_SUBTRACT) { PostMessageW(hwnd, WM_APP_ZOOM, 3, 0); return 0; }
      }
      if (wp == VK_ESCAPE) {
        post_event(EV_BACK, 0, 0, 0);
        return 0;
      }
      int ak = vk_to_android_keycode(wp);
      if (ak != 0 && ak != 62 /* space handled by WM_CHAR */) {
        post_event(EV_KEY, 0, 0, (float)ak);
        return 0;
      }
      return 0;
    }

    case WM_CHAR: {
      uint32_t ch = (uint32_t)wp;
      if (ch >= 32 && ch != 127) {
        post_event(EV_CHAR, 0.0f, 0.0f, (float)ch);
      }
      return 0;
    }

    default:
      return DefWindowProcW(hwnd, msg, wp, lp);
  }
}

static DWORD WINAPI ui_thread_proc(LPVOID param) {
  (void)param;
  // Enable Per-Monitor V2 DPI awareness dynamically if available
  HMODULE u32 = GetModuleHandleW(L"user32.dll");
  if (u32) {
    typedef BOOL (WINAPI *SetDpiCtxFn)(HANDLE);
    SetDpiCtxFn fn = (SetDpiCtxFn)(void *)GetProcAddress(u32, "SetProcessDpiAwarenessContext");
    if (fn) fn((HANDLE)(intptr_t)-4 /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 */);
  }

  HINSTANCE hinst = GetModuleHandleW(NULL);
  WNDCLASSEXW wc;
  memset(&wc, 0, sizeof(wc));
  wc.cbSize = sizeof(wc);
  wc.style = CS_HREDRAW | CS_VREDRAW;
  wc.lpfnWndProc = sim_wnd_proc;
  wc.hInstance = hinst;
  wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
  wc.hIcon = LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION);
  wc.lpszClassName = L"ApksimWin32Window";
  RegisterClassExW(&wc);

  g_menubar = build_menus();
  DWORD style = WS_OVERLAPPEDWINDOW;
  if (g_open_fixed) style &= ~(WS_THICKFRAME | WS_MAXIMIZEBOX);
  DWORD ex = g_float_on_top ? WS_EX_TOPMOST : 0;

  int cw = 0, ch = 0;
  desired_client_size(&cw, &ch);
  RECT r = {0, 0, cw, ch};
  AdjustWindowRectEx(&r, style, g_menubar != NULL, ex);
  int ww = r.right - r.left;
  int wh = r.bottom - r.top;

  int wx = g_has_origin ? g_open_x : CW_USEDEFAULT;
  int wy = g_has_origin ? g_open_y : CW_USEDEFAULT;

  g_hwnd = CreateWindowExW(ex, wc.lpszClassName, g_title, style,
                           wx, wy, ww, wh, NULL, g_menubar, hinst, NULL);
  if (g_hwnd) {
    if (g_float_on_top && g_menubar) {
      CheckMenuItem(g_menubar, IDM_FLOAT_TOP, MF_BYCOMMAND | MF_CHECKED);
    }
    int show = SW_SHOWNORMAL;
    if (g_win_mode == WIN_NOFOCUS || g_win_mode == WIN_BACKGROUND) show = SW_SHOWNOACTIVATE;
    else if (g_win_mode == WIN_MINIMIZED) show = SW_SHOWMINNOACTIVE;
    else if (g_win_mode == WIN_HIDDEN) show = SW_HIDE;
    ShowWindow(g_hwnd, show);
    if (g_win_mode == WIN_BACKGROUND) {
      SetWindowPos(g_hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    UpdateWindow(g_hwnd);
  }
  SetEvent(g_ready_event);

  MSG msg;
  while (GetMessageW(&msg, NULL, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  return 0;
}

// ---------------------------------------------------------------- Minimal PNG / PPM snapshot writer
static void write_be32(FILE *f, uint32_t v) {
  uint8_t b[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v};
  fwrite(b, 1, 4, f);
}

static uint32_t crc32_update(uint32_t crc, const uint8_t *buf, size_t len) {
  static uint32_t tbl[256];
  static int init = 0;
  if (!init) {
    for (uint32_t i = 0; i < 256; i++) {
      uint32_t c = i;
      for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320U ^ (c >> 1)) : (c >> 1);
      tbl[i] = c;
    }
    init = 1;
  }
  for (size_t i = 0; i < len; i++) crc = tbl[(crc ^ buf[i]) & 0xFF] ^ (crc >> 8);
  return crc;
}

static void write_png_chunk(FILE *f, const char type[4], const uint8_t *data, size_t len) {
  write_be32(f, (uint32_t)len);
  fwrite(type, 1, 4, f);
  if (len > 0) fwrite(data, 1, len, f);
  uint32_t crc = 0xFFFFFFFFU;
  crc = crc32_update(crc, (const uint8_t *)type, 4);
  if (len > 0) crc = crc32_update(crc, data, len);
  write_be32(f, crc ^ 0xFFFFFFFFU);
}

static void write_snapshot_file(const wchar_t *path, const uint8_t *bgra, int w, int h) {
  if (!path || !bgra || w <= 0 || h <= 0) return;
  size_t plen = wcslen(path);
  int is_png = (plen >= 4 && _wcsicmp(path + plen - 4, L".png") == 0);
  FILE *f = _wfopen(path, L"wb");
  if (!f) return;

  if (!is_png) {
    // Binary PPM (P6) matching native/simwindow.m
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    uint8_t *row = (uint8_t *)malloc((size_t)w * 3);
    if (row) {
      for (int y = 0; y < h; y++) {
        const uint8_t *src = bgra + (size_t)y * (size_t)w * 4;
        for (int x = 0; x < w; x++) {
          row[x * 3 + 0] = src[x * 4 + 2];
          row[x * 3 + 1] = src[x * 4 + 1];
          row[x * 3 + 2] = src[x * 4 + 0];
        }
        fwrite(row, 1, (size_t)w * 3, f);
      }
      free(row);
    }
    fclose(f);
    return;
  }

  // Valid uncompressed (stored-deflate) 24-bit RGB PNG with zero external dependencies
  static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
  fwrite(sig, 1, 8, f);
  uint8_t ihdr[13] = {
    (uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w,
    (uint8_t)(h >> 24), (uint8_t)(h >> 16), (uint8_t)(h >> 8), (uint8_t)h,
    8, 2, 0, 0, 0
  };
  write_png_chunk(f, "IHDR", ihdr, 13);

  size_t stride = (size_t)w * 3 + 1;
  size_t raw_len = stride * (size_t)h;
  uint8_t *raw = (uint8_t *)malloc(raw_len);
  if (raw) {
    uint32_t s1 = 1, s2 = 0;
    for (int y = 0; y < h; y++) {
      uint8_t *dst = raw + (size_t)y * stride;
      const uint8_t *src = bgra + (size_t)y * (size_t)w * 4;
      dst[0] = 0; // filter None
      for (int x = 0; x < w; x++) {
        dst[1 + x * 3 + 0] = src[x * 4 + 2];
        dst[1 + x * 3 + 1] = src[x * 4 + 1];
        dst[1 + x * 3 + 2] = src[x * 4 + 0];
      }
      for (size_t i = 0; i < stride; i++) {
        s1 = (s1 + dst[i]) % 65521U;
        s2 = (s2 + s1) % 65521U;
      }
    }
    size_t blocks = (raw_len + 65534) / 65535;
    size_t zlen = 2 + raw_len + blocks * 5 + 4;
    uint8_t *zbuf = (uint8_t *)malloc(zlen);
    if (zbuf) {
      size_t pos = 0;
      zbuf[pos++] = 0x78;
      zbuf[pos++] = 0x01;
      size_t off = 0;
      while (off < raw_len) {
        size_t chunk = raw_len - off;
        if (chunk > 65535) chunk = 65535;
        int last = (off + chunk == raw_len);
        zbuf[pos++] = last ? 0x01 : 0x00;
        uint16_t len16 = (uint16_t)chunk;
        uint16_t nlen16 = (uint16_t)(~len16);
        zbuf[pos++] = (uint8_t)(len16 & 0xFF);
        zbuf[pos++] = (uint8_t)(len16 >> 8);
        zbuf[pos++] = (uint8_t)(nlen16 & 0xFF);
        zbuf[pos++] = (uint8_t)(nlen16 >> 8);
        memcpy(zbuf + pos, raw + off, chunk);
        pos += chunk;
        off += chunk;
      }
      uint32_t adler = (s2 << 16) | s1;
      zbuf[pos++] = (uint8_t)(adler >> 24);
      zbuf[pos++] = (uint8_t)(adler >> 16);
      zbuf[pos++] = (uint8_t)(adler >> 8);
      zbuf[pos++] = (uint8_t)adler;
      write_png_chunk(f, "IDAT", zbuf, pos);
      free(zbuf);
    }
    free(raw);
  }
  write_png_chunk(f, "IEND", NULL, 0);
  fclose(f);
}

// ---------------------------------------------------------------- Async dialogs (Ask & File Picker)
typedef struct {
  wchar_t *title;
  wchar_t *msg;
  int btn_count;
} AskArgs;

static DWORD WINAPI ask_thread_proc(LPVOID p) {
  AskArgs *a = (AskArgs *)p;
  UINT flags = MB_ICONINFORMATION | (a->btn_count >= 2 ? MB_OKCANCEL : MB_OK);
  int r = MessageBoxW(g_hwnd, a->msg ? a->msg : L"", a->title ? a->title : L"apksim", flags);
  g_ask_answer = (r == IDOK || r == IDYES) ? 0 : 1;
  free(a->title);
  free(a->msg);
  free(a);
  return 0;
}

typedef struct {
  int multiple;
} PickArgs;

static DWORD WINAPI pick_thread_proc(LPVOID p) {
  PickArgs *a = (PickArgs *)p;
  wchar_t *buf = (wchar_t *)calloc(32768, sizeof(wchar_t));
  OPENFILENAMEW ofn;
  memset(&ofn, 0, sizeof(ofn));
  ofn.lStructSize = sizeof(ofn);
  ofn.hwndOwner = g_hwnd;
  ofn.lpstrFilter = L"All Files (*.*)\0*.*\0";
  ofn.lpstrFile = buf;
  ofn.nMaxFile = 32767;
  ofn.Flags = OFN_FILEMUSTEXIST | OFN_EXPLORER | (a->multiple ? OFN_ALLOWMULTISELECT : 0);
  if (GetOpenFileNameW(&ofn)) {
    // Convert multi-select double-null list into newline-separated full paths
    if (a->multiple && buf[wcslen(buf) + 1] != L'\0') {
      wchar_t *dir = buf;
      size_t dlen = wcslen(dir);
      wchar_t *out = (wchar_t *)calloc(65536, sizeof(wchar_t));
      size_t pos = 0;
      for (wchar_t *f = dir + dlen + 1; *f; f += wcslen(f) + 1) {
        if (pos > 0 && pos < 65530) out[pos++] = L'\n';
        pos += (size_t)_snwprintf(out + pos, 65535 - pos, L"%s\\%s", dir, f);
      }
      g_pick_result = out;
      free(buf);
    } else {
      g_pick_result = buf;
    }
  } else {
    free(buf);
    g_pick_result = _wcsdup(L"");
  }
  g_pick_done = 1;
  free(a);
  return 0;
}

// ---------------------------------------------------------------- JNI Exports (all 47 SimWindow natives)

JNIEXPORT jlong JNICALL Java_dev_apksim_SimWindow_nativeWaitInput(JNIEnv *env, jclass c, jlong seen, jint timeoutMs) {
  (void)env; (void)c;
  ensure_sync();
  EnterCriticalSection(&g_qlock);
  if (g_qseq == seen) {
    SleepConditionVariableCS(&g_qcond, &g_qlock, timeoutMs > 0 ? (DWORD)timeoutMs : 0);
  }
  jlong now = (jlong)g_qseq;
  LeaveCriticalSection(&g_qlock);
  return now;
}

JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativeCursor(JNIEnv *env, jclass c, jfloat x, jfloat y, jboolean pressed, jboolean hide) {
  (void)env; (void)c;
  g_cursor_x = x;
  g_cursor_y = y;
  g_cursor_pressed = pressed ? 1 : 0;
  g_cursor_visible = hide ? 0 : 1;
  if (g_hwnd) PostMessageW(g_hwnd, WM_APP_INVALIDATE, 0, 0);
}

JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativeTapSpot(JNIEnv *env, jclass c, jint pointer, jfloat x, jfloat y, jint phase, jfloat radius) {
  (void)env; (void)c; (void)pointer; (void)radius;
  if (phase == 2) {
    g_cursor_visible = 0;
  } else if (isfinite(x) && isfinite(y)) {
    g_cursor_x = x;
    g_cursor_y = y;
    g_cursor_pressed = (phase == 0);
    g_cursor_visible = (phase == 0);
  }
  if (g_hwnd) PostMessageW(g_hwnd, WM_APP_INVALIDATE, 0, 0);
}

JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativeCanvas(JNIEnv *env, jclass c, jobjectArray launch, jboolean shown, jboolean preview, jboolean sharePreview) {
  (void)env; (void)c; (void)launch; (void)shown; (void)preview; (void)sharePreview;
}

JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativeOpenFloating(JNIEnv *env, jclass c) { (void)env; (void)c; g_float_on_top = 1; }
JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativeOpenFixed(JNIEnv *env, jclass c) { (void)env; (void)c; g_open_fixed = 1; }
JNIEXPORT jboolean JNICALL Java_dev_apksim_SimWindow_nativeFloating(JNIEnv *env, jclass c) { (void)env; (void)c; return g_float_on_top ? JNI_TRUE : JNI_FALSE; }

JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativeSetOpenOrigin(JNIEnv *env, jclass c, jint x, jint y) {
  (void)env; (void)c;
  g_open_x = x;
  g_open_y = y;
  g_has_origin = 1;
}

JNIEXPORT jstring JNICALL Java_dev_apksim_SimWindow_nativeRestartPlacement(JNIEnv *env, jclass c) {
  (void)c;
  if (!g_hwnd) return NULL;
  RECT r;
  if (!GetWindowRect(g_hwnd, &r)) return NULL;
  char buf[128];
  snprintf(buf, sizeof(buf), "%ld %ld %d %d", r.left, r.top, IsWindowVisible(g_hwnd) ? 1 : 0, g_float_on_top ? 1 : 0);
  return (*env)->NewStringUTF(env, buf);
}

JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativeOpen(JNIEnv *env, jclass c, jint w, jint h, jfloat scale, jstring title, jint xOffset, jint mode) {
  (void)c;
  ensure_sync();
  ensure_fblock();
  g_dev_w = w > 0 ? w : 1080;
  g_dev_h = h > 0 ? h : 2400;
  g_dev_scale = scale > 0.1f ? scale : 2.625f;
  g_win_mode = mode;
  if (xOffset != 0 && !g_has_origin) {
    g_open_x = 80 + xOffset;
    g_open_y = 80;
    g_has_origin = 1;
  }
  wchar_t *wt = jstring_to_wide(env, title);
  if (wt) {
    wcsncpy(g_title, wt, 511);
    g_title[511] = L'\0';
    free(wt);
  }
  g_ready_event = CreateEventW(NULL, TRUE, FALSE, NULL);
  g_ui_thread = CreateThread(NULL, 0, ui_thread_proc, NULL, 0, NULL);
  if (g_ready_event) {
    WaitForSingleObject(g_ready_event, 5000);
    CloseHandle(g_ready_event);
    g_ready_event = NULL;
  }
}

JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativePresent(JNIEnv *env, jclass c, jobject buffer) {
  (void)c;
  if (!buffer) return;
  uint8_t *src = (uint8_t *)(*env)->GetDirectBufferAddress(env, buffer);
  jlong cap = (*env)->GetDirectBufferCapacity(env, buffer);
  int w = g_dev_w, h = g_dev_h;
  size_t need = (size_t)w * (size_t)h * 4;
  if (!src || w <= 0 || h <= 0 || cap < (jlong)need) return;

  ensure_fblock();
  EnterCriticalSection(&g_fblock);
  if (g_fb_w != w || g_fb_h != h || !g_fb) {
    uint8_t *nb = (uint8_t *)realloc(g_fb, need);
    if (nb) {
      g_fb = nb;
      g_fb_w = w;
      g_fb_h = h;
    }
  }
  if (g_fb && g_fb_w == w && g_fb_h == h) {
    memcpy(g_fb, src, need);
    g_commits++;
  }
  LeaveCriticalSection(&g_fblock);

  if (g_hwnd) PostMessageW(g_hwnd, WM_APP_PRESENT, 0, 0);
}

JNIEXPORT jstring JNICALL Java_dev_apksim_SimWindow_nativeRecordStart(JNIEnv *env, jclass c, jstring jpath) {
  (void)c; (void)jpath;
  return (*env)->NewStringUTF(env, "native movie recording is not yet implemented on Win32 (use screenshot or MJPEG)");
}

JNIEXPORT jlong JNICALL Java_dev_apksim_SimWindow_nativeRecordStop(JNIEnv *env, jclass c) { (void)env; (void)c; return -1; }

JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativeSetSystemBars(JNIEnv *env, jclass c, jint statusPx, jint navPx, jboolean darkStatus, jboolean darkNav, jboolean navButtons, jint cutoutL, jint cutoutR) {
  (void)env; (void)c;
  g_bar_status_px = statusPx;
  g_bar_nav_px = navPx;
  g_bar_dark_status = darkStatus ? 1 : 0;
  g_bar_dark_handle = darkNav ? 1 : 0;
  g_bar_nav_buttons = navButtons ? 1 : 0;
  g_bar_cutout_l = cutoutL;
  g_bar_cutout_r = cutoutR;
  if (g_hwnd) PostMessageW(g_hwnd, WM_APP_INVALIDATE, 0, 0);
}

JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativeZoom(JNIEnv *env, jclass c, jint how) {
  (void)env; (void)c;
  if (g_hwnd) PostMessageW(g_hwnd, WM_APP_ZOOM, (WPARAM)how, 0);
}

JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativeResize(JNIEnv *env, jclass c, jint w, jint h, jboolean actualSize) {
  (void)env; (void)c;
  if (w > 0 && h > 0) {
    g_dev_w = w;
    g_dev_h = h;
    if (actualSize) g_zoom = 1.0f;
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_RESIZE, 0, 0);
  }
}

JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativeSetTitle(JNIEnv *env, jclass c, jstring title) {
  (void)c;
  wchar_t *wt = jstring_to_wide(env, title);
  if (!wt) return;
  wcsncpy(g_title, wt, 511);
  g_title[511] = L'\0';
  free(wt);
  if (g_hwnd) PostMessageW(g_hwnd, WM_APP_TITLE, 0, 0);
}

JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativeSetTimeZone(JNIEnv *env, jclass c, jstring zone) { (void)env; (void)c; (void)zone; }

JNIEXPORT jint JNICALL Java_dev_apksim_SimWindow_nativeDragResize(JNIEnv *env, jclass c, jint wPts, jint hPts, jint ms) {
  (void)env; (void)c; (void)ms;
  if (g_in_size_move) return 1;
  if (g_hwnd && wPts > 0 && hPts > 0) {
    float nw = (float)wPts * g_dev_scale;
    float nh = (float)hPts * g_dev_scale;
    post_event(EV_RESIZE, nw, nh, 1.0f);
  }
  return 0;
}

JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativeFoldWarm(JNIEnv *env, jclass c) { (void)env; (void)c; }
JNIEXPORT jboolean JNICALL Java_dev_apksim_SimWindow_nativeFoldBegin(JNIEnv *env, jclass c, jint hinge, jfloat thickness, jbyteArray back, jint edge, jfloatArray geom) {
  (void)env; (void)c; (void)hinge; (void)thickness; (void)back; (void)edge; (void)geom;
  return JNI_FALSE;
}
JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativeFoldZoom(JNIEnv *env, jclass c, jfloat ratio) { (void)env; (void)c; (void)ratio; }
JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativeFoldRun(JNIEnv *env, jclass c, jboolean closing, jint ms) { (void)env; (void)c; (void)closing; (void)ms; }

JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativeSetSkin(JNIEnv *env, jclass c, jbyteArray jframe, jint frameTurns, jbyteArray jmask, jint maskTurns, jint outerW, jint outerH, jintArray jhole, jint screenX, jint screenY, jint cornerRadius) {
  (void)env; (void)c; (void)jframe; (void)frameTurns; (void)jmask; (void)maskTurns;
  (void)outerW; (void)outerH; (void)jhole; (void)screenX; (void)screenY; (void)cornerRadius;
}

JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativeSetSkinMenu(JNIEnv *env, jclass c, jobjectArray jtitles) {
  (void)c;
  if (!g_skin_menu || !jtitles) return;
  while (GetMenuItemCount(g_skin_menu) > 1) DeleteMenu(g_skin_menu, 1, MF_BYPOSITION);
  jsize n = (*env)->GetArrayLength(env, jtitles);
  for (jsize i = 0; i < n && i < 90; i++) {
    jstring jt = (jstring)(*env)->GetObjectArrayElement(env, jtitles, i);
    wchar_t *wt = jstring_to_wide(env, jt);
    if (wt) {
      AppendMenuW(g_skin_menu, MF_STRING, (UINT_PTR)(IDM_SKIN_BASE + 1 + i), wt);
      free(wt);
    }
    if (jt) (*env)->DeleteLocalRef(env, jt);
  }
}

JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativeClick(JNIEnv *env, jclass c, jfloat x, jfloat y) {
  (void)env; (void)c;
  float dx = x * g_dev_scale, dy = y * g_dev_scale;
  post_event(EV_DOWN, dx, dy, 0.0f);
  post_event(EV_UP, dx, dy, 0.0f);
}

JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativeShowKeyboard(JNIEnv *env, jclass c, jint px) {
  (void)env; (void)c;
  g_kbd_px = px;
  if (g_hwnd) PostMessageW(g_hwnd, WM_APP_INVALIDATE, 0, 0);
}

JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativeShowBanner(JNIEnv *env, jclass c, jstring japp, jstring jtitle, jstring jtext) {
  (void)c; (void)japp;
  wchar_t *wt = jstring_to_wide(env, jtitle);
  wchar_t *wm = jstring_to_wide(env, jtext);
  wcsncpy(g_banner_title, wt ? wt : L"", 255);
  wcsncpy(g_banner_text, wm ? wm : L"", 511);
  free(wt);
  free(wm);
  g_banner_visible = 1;
  if (g_hwnd) PostMessageW(g_hwnd, WM_APP_INVALIDATE, 0, 0);
}

JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativeHideBanner(JNIEnv *env, jclass c) {
  (void)env; (void)c;
  g_banner_visible = 0;
  if (g_hwnd) PostMessageW(g_hwnd, WM_APP_INVALIDATE, 0, 0);
}

JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativeAsk(JNIEnv *env, jclass c, jstring jtitle, jstring jmessage, jobjectArray jbuttons) {
  (void)c;
  g_ask_answer = -1;
  AskArgs *a = (AskArgs *)calloc(1, sizeof(AskArgs));
  if (!a) return;
  a->title = jstring_to_wide(env, jtitle);
  a->msg = jstring_to_wide(env, jmessage);
  a->btn_count = jbuttons ? (*env)->GetArrayLength(env, jbuttons) : 1;
  HANDLE th = CreateThread(NULL, 0, ask_thread_proc, a, 0, NULL);
  if (th) CloseHandle(th);
}

JNIEXPORT jint JNICALL Java_dev_apksim_SimWindow_nativeAskAnswer(JNIEnv *env, jclass c) { (void)env; (void)c; return g_ask_answer; }
JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativeDismissAsk(JNIEnv *env, jclass c) { (void)env; (void)c; g_ask_answer = -2; }

JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativePickFiles(JNIEnv *env, jclass c, jstring jtypes, jboolean multiple) {
  (void)env; (void)c; (void)jtypes;
  g_pick_done = 0;
  free(g_pick_result);
  g_pick_result = NULL;
  PickArgs *a = (PickArgs *)calloc(1, sizeof(PickArgs));
  if (!a) return;
  a->multiple = multiple ? 1 : 0;
  HANDLE th = CreateThread(NULL, 0, pick_thread_proc, a, 0, NULL);
  if (th) CloseHandle(th);
}

JNIEXPORT jstring JNICALL Java_dev_apksim_SimWindow_nativePickResult(JNIEnv *env, jclass c) {
  (void)c;
  if (!g_pick_done) return NULL;
  return wide_to_jstring(env, g_pick_result ? g_pick_result : L"");
}

JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativeDismissPick(JNIEnv *env, jclass c) { (void)env; (void)c; g_pick_done = 1; }

JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativeShare(JNIEnv *env, jclass c, jstring jtext, jstring jpath) {
  (void)c;
  wchar_t *wp = jstring_to_wide(env, jpath);
  if (wp && wp[0]) {
    ShellExecuteW(g_hwnd, L"open", wp, NULL, NULL, SW_SHOWNORMAL);
    free(wp);
    return;
  }
  free(wp);
  wchar_t *wt = jstring_to_wide(env, jtext);
  if (wt && wt[0]) {
    if (OpenClipboard(g_hwnd)) {
      EmptyClipboard();
      size_t bytes = (wcslen(wt) + 1) * sizeof(wchar_t);
      HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, bytes);
      if (hg) {
        memcpy(GlobalLock(hg), wt, bytes);
        GlobalUnlock(hg);
        SetClipboardData(CF_UNICODETEXT, hg);
      }
      CloseClipboard();
    }
  }
  free(wt);
}

JNIEXPORT jboolean JNICALL Java_dev_apksim_SimWindow_nativeWebAuth(JNIEnv *env, jclass c, jstring jurl, jstring jscheme, jstring jhost, jstring jpath) {
  (void)c; (void)jscheme; (void)jhost; (void)jpath;
  wchar_t *wu = jstring_to_wide(env, jurl);
  if (!wu) return JNI_FALSE;
  HINSTANCE r = ShellExecuteW(g_hwnd, L"open", wu, NULL, NULL, SW_SHOWNORMAL);
  free(wu);
  return ((intptr_t)r > 32) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jstring JNICALL Java_dev_apksim_SimWindow_nativeWebAuthResult(JNIEnv *env, jclass c) { (void)env; (void)c; return NULL; }

JNIEXPORT jstring JNICALL Java_dev_apksim_SimWindow_nativeTakeText(JNIEnv *env, jclass c) {
  (void)c;
  if (!g_take_text) return NULL;
  jstring s = wide_to_jstring(env, g_take_text);
  free(g_take_text);
  g_take_text = NULL;
  return s;
}

JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativeSetMenuState(JNIEnv *env, jclass c, jint tag, jboolean on) {
  (void)env; (void)c;
  if (g_hwnd) PostMessageW(g_hwnd, WM_APP_MENU_STATE, (WPARAM)tag, (LPARAM)(on ? 1 : 0));
}

JNIEXPORT jlong JNICALL Java_dev_apksim_SimWindow_nativeClipboardChangeCount(JNIEnv *env, jclass c) {
  (void)env; (void)c;
  return (jlong)GetClipboardSequenceNumber();
}

JNIEXPORT jlong JNICALL Java_dev_apksim_SimWindow_nativeSetClipboardText(JNIEnv *env, jclass c, jstring jtext) {
  (void)c;
  wchar_t *wt = jstring_to_wide(env, jtext);
  if (wt && OpenClipboard(g_hwnd)) {
    EmptyClipboard();
    size_t bytes = (wcslen(wt) + 1) * sizeof(wchar_t);
    HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (hg) {
      memcpy(GlobalLock(hg), wt, bytes);
      GlobalUnlock(hg);
      SetClipboardData(CF_UNICODETEXT, hg);
    }
    CloseClipboard();
  }
  free(wt);
  return (jlong)GetClipboardSequenceNumber();
}

JNIEXPORT jint JNICALL Java_dev_apksim_SimWindow_nativePoll(JNIEnv *env, jclass c, jfloatArray out) {
  (void)c;
  ensure_sync();
  EnterCriticalSection(&g_qlock);
  if (g_qhead == g_qtail) {
    LeaveCriticalSection(&g_qlock);
    return 0;
  }
  SimEvent e = g_queue[g_qhead];
  g_qhead = (g_qhead + 1) % QUEUE_SIZE;
  LeaveCriticalSection(&g_qlock);
  float waited = (float)(now_nanos() - e.nanos) / 1e6f;
  jfloat vals[5] = {(float)e.type, e.x, e.y, e.v, waited};
  (*env)->SetFloatArrayRegion(env, out, 0, 5, vals);
  return 1;
}

JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativeWindowSnapshot(JNIEnv *env, jclass c, jstring jpath) {
  (void)c;
  wchar_t *wp = jstring_to_wide(env, jpath);
  if (!wp) return;
  ensure_fblock();
  EnterCriticalSection(&g_fblock);
  if (g_fb && g_fb_w > 0 && g_fb_h > 0) {
    size_t sz = (size_t)g_fb_w * (size_t)g_fb_h * 4;
    uint8_t *copy = (uint8_t *)malloc(sz);
    int w = g_fb_w, h = g_fb_h;
    if (copy) {
      memcpy(copy, g_fb, sz);
      LeaveCriticalSection(&g_fblock);
      write_snapshot_file(wp, copy, w, h);
      free(copy);
      free(wp);
      return;
    }
  }
  LeaveCriticalSection(&g_fblock);
  free(wp);
}

JNIEXPORT jint JNICALL Java_dev_apksim_SimWindow_nativeDisplayImage(JNIEnv *env, jclass c, jobject buffer, jint w, jint h) {
  (void)c;
  if (!buffer || w <= 0 || h <= 0) return 0;
  uint8_t *dst = (uint8_t *)(*env)->GetDirectBufferAddress(env, buffer);
  jlong cap = (*env)->GetDirectBufferCapacity(env, buffer);
  size_t need = (size_t)w * (size_t)h * 4;
  if (!dst || cap < (jlong)need) return 0;

  ensure_fblock();
  EnterCriticalSection(&g_fblock);
  int ok = 0;
  if (g_fb && g_fb_w == w && g_fb_h == h) {
    memcpy(dst, g_fb, need);
    ok = 1;
  }
  LeaveCriticalSection(&g_fblock);
  return ok;
}

JNIEXPORT jstring JNICALL Java_dev_apksim_SimWindow_nativeDisplayInfo(JNIEnv *env, jclass c) {
  (void)c;
  char buf[128];
  snprintf(buf, sizeof(buf), "win32 %dx%d scale=%.2f zoom=%.2f commits=%lld", g_dev_w, g_dev_h, g_dev_scale, g_zoom, g_commits);
  return (*env)->NewStringUTF(env, buf);
}

JNIEXPORT jlong JNICALL Java_dev_apksim_SimWindow_nativeUntilVsync(JNIEnv *env, jclass c) {
  (void)env; (void)c;
  if (!g_hwnd || !IsWindowVisible(g_hwnd) || IsIconic(g_hwnd)) return -1;
  // Query DWM composition timing if available for real monitor refresh rate
  static HMODULE dwm = NULL;
  static int dwm_tried = 0;
  typedef HRESULT (WINAPI *DwmTimingFn)(HWND, DWM_TIMING_INFO *);
  static DwmTimingFn dwm_fn = NULL;
  if (!dwm_tried) {
    dwm_tried = 1;
    dwm = LoadLibraryW(L"dwmapi.dll");
    if (dwm) dwm_fn = (DwmTimingFn)(void *)GetProcAddress(dwm, "DwmGetCompositionTimingInfo");
  }
  if (dwm_fn) {
    DWM_TIMING_INFO ti;
    memset(&ti, 0, sizeof(ti));
    ti.cbSize = sizeof(ti);
    if (SUCCEEDED(dwm_fn(NULL, &ti)) && ti.rateRefresh.uiNumerator > 0 && ti.rateRefresh.uiDenominator > 0) {
      double hz = (double)ti.rateRefresh.uiNumerator / (double)ti.rateRefresh.uiDenominator;
      if (hz >= 24.0 && hz <= 360.0) g_vsync_period_ns = (long long)(1e9 / hz);
    }
  }
  uint64_t now = now_nanos();
  uint64_t rem = (uint64_t)g_vsync_period_ns - (now % (uint64_t)g_vsync_period_ns);
  return (jlong)rem;
}

JNIEXPORT jlong JNICALL Java_dev_apksim_SimWindow_nativeVsyncPeriod(JNIEnv *env, jclass c) {
  (void)env; (void)c;
  return (jlong)g_vsync_period_ns;
}

JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativeSetCloseHides(JNIEnv *env, jclass c, jboolean on) {
  (void)env; (void)c;
  g_close_hides = on ? 1 : 0;
}

JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativeClose(JNIEnv *env, jclass c) {
  (void)env; (void)c;
  if (g_hwnd) PostMessageW(g_hwnd, WM_APP_CLOSE_WIN, 0, 0);
}

JNIEXPORT jstring JNICALL Java_dev_apksim_SimWindow_nativeVsyncStats(JNIEnv *env, jclass c) {
  (void)c;
  char buf[128];
  double hz = g_vsync_period_ns > 0 ? (1e9 / (double)g_vsync_period_ns) : 60.0;
  snprintf(buf, sizeof(buf), "screen: win32 %.1f Hz, commits=%lld", hz, g_commits);
  return (*env)->NewStringUTF(env, buf);
}

JNIEXPORT jstring JNICALL Java_dev_apksim_SimWindow_nativeClipboardText(JNIEnv *env, jclass c) {
  (void)c;
  wchar_t *wt = read_clipboard_wide();
  if (!wt) return NULL;
  jstring js = wide_to_jstring(env, wt);
  free(wt);
  return js;
}

JNIEXPORT jint JNICALL Java_dev_apksim_SimWindow_nativePaste(JNIEnv *env, jclass c) {
  (void)env; (void)c;
  return (jint)paste_clipboard();
}

JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativeWindowMode(JNIEnv *env, jclass c, jint mode) {
  (void)env; (void)c;
  if (g_hwnd) PostMessageW(g_hwnd, WM_APP_MODE, (WPARAM)mode, 0);
}

JNIEXPORT void JNICALL Java_dev_apksim_SimWindow_nativeSetFloat(JNIEnv *env, jclass c, jint on) {
  (void)env; (void)c;
  if (g_hwnd) PostMessageW(g_hwnd, WM_APP_FLOAT, (WPARAM)on, 0);
}

JNIEXPORT jstring JNICALL Java_dev_apksim_SimWindow_nativeWindowState(JNIEnv *env, jclass c) {
  (void)c;
  if (!g_hwnd) return (*env)->NewStringUTF(env, "closed");
  const char *st = !IsWindowVisible(g_hwnd) ? "hidden"
                 : IsIconic(g_hwnd) ? "minimized"
                 : (GetForegroundWindow() == g_hwnd) ? "front" : "nofocus";
  char buf[128];
  snprintf(buf, sizeof(buf), "%s%s", st, g_float_on_top ? " float" : "");
  return (*env)->NewStringUTF(env, buf);
}
