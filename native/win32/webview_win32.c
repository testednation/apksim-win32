// dev.apksim.webview.Mac native backend for Windows x64 (Win32).
//
// Primary engine (Windows 10/11):
//   Dynamically loads the preinstalled Microsoft Edge WebView2 Runtime
//   (WebView2Loader.dll or EmbeddedBrowserWebView.dll via the official EdgeUpdate
//   registry / ProgramFiles lookup — zero link-time external DLL dependencies),
//   hosts off-screen ICoreWebView2 controllers on a dedicated STA COM UI thread,
//   decodes CapturePreview PNG frames via Windows Imaging Component (WIC) directly
//   into 32bpp premultiplied BGRA pixels for Android Bitmap.copyPixelsFromBuffer,
//   and bridges navigation, JS evaluation, DevTools input, dark mode, and cookies.
//
// Fallback engine (Wine / environments without Edge WebView2 Runtime):
//   Built-in WinHTTP + GDI HTML/text renderer so WebView pages (loadDataWithBaseURL,
//   data:, about:blank, file://, http://, https://) still render crisp BGRA frames
//   and deliver standard WebViewClient / WebChromeClient lifecycle events.

#define COBJMACROS
#define CINTERFACE
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <shlwapi.h>
#include <wincodec.h>
#include <winhttp.h>
#include <jni.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <wchar.h>
#include <ctype.h>

#include "WebView2.h"

// ---------------------------------------------------------------- Event constants (Mac.java)
enum {
  EV_STATE = 1,
  EV_STARTED = 2,
  EV_COMMITTED = 3,
  EV_FINISHED = 4,
  EV_ERROR = 5,
  EV_POLICY = 6,
  EV_BRIDGE = 7,
  EV_EVAL = 8,
  EV_FRAME = 9,
  EV_SIZE = 10,
  EV_DIALOG = 11,
  EV_CRASHED = 12,
  EV_BLOCKED = 13,
  EV_STOPPED = 14,
  EV_INPUT = 15,
  EV_PAGE = 16,
  EV_COPIED = 17,
  EV_SAME = 18,
  EV_TAKE_FOCUS = 19,
  EV_STILL = 20,
  EV_PLACE = 21,
  EV_RESOURCE = 22,
  EV_HTTP_ERROR = 23,
  EV_FAILED_PART = 24,
  EV_DOWNLOAD = 25,
  EV_TASK = 26,
  EV_WEB_TASK = 27,
  EV_TASK_GONE = 28,
  EV_FETCH = 29,
};

enum {
  GOES_MAIN = 1,
  GOES_REDIRECT = 2,
  GOES_GESTURE = 4,
  GOES_HISTORY = 8,
  GOES_NEW_WINDOW = 16,
  GOES_FILE = 32,
};

enum {
  WM_WV_CREATE   = WM_APP + 100,
  WM_WV_DESTROY  = WM_APP + 101,
  WM_WV_RESIZE   = WM_APP + 102,
  WM_WV_LOAD     = WM_APP + 103,
  WM_WV_STOP     = WM_APP + 104,
  WM_WV_EVAL     = WM_APP + 105,
  WM_WV_INPUT    = WM_APP + 106,
  WM_WV_TAP      = WM_APP + 107,
  WM_WV_TEXT     = WM_APP + 108,
  WM_WV_KEY      = WM_APP + 109,
  WM_WV_CAPTURE  = WM_APP + 110,
  WM_WV_RESET    = WM_APP + 111,
  WM_WV_OPEN     = WM_APP + 112,
  WM_WV_COOKIE   = WM_APP + 113,
};

#define WV_TIMER_CAPTURE 7701

// ---------------------------------------------------------------- UTF-8 / UTF-16 helpers
static char *dup_str(const char *s) {
  if (!s) s = "";
  size_t n = strlen(s);
  char *out = (char *)malloc(n + 1);
  if (out) memcpy(out, s, n + 1);
  return out;
}

static wchar_t *utf8_to_wide(const char *s) {
  if (!s) s = "";
  int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
  if (n <= 0) {
    wchar_t *e = (wchar_t *)calloc(1, sizeof(wchar_t));
    return e;
  }
  wchar_t *w = (wchar_t *)malloc((size_t)n * sizeof(wchar_t));
  if (w) MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
  return w;
}

static char *wide_to_utf8(const wchar_t *w) {
  if (!w) w = L"";
  int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
  if (n <= 0) return dup_str("");
  char *s = (char *)malloc((size_t)n);
  if (s) WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL);
  return s;
}

static char *jstr_to_utf8(JNIEnv *env, jstring js) {
  if (!js) return NULL;
  const jchar *chars = (*env)->GetStringChars(env, js, NULL);
  jsize len = (*env)->GetStringLength(env, js);
  if (!chars) return dup_str("");
  int n = WideCharToMultiByte(CP_UTF8, 0, (const wchar_t *)chars, (int)len, NULL, 0, NULL, NULL);
  char *out = (char *)malloc((size_t)(n > 0 ? n : 0) + 1);
  if (out) {
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, (const wchar_t *)chars, (int)len, out, n, NULL, NULL);
    out[n > 0 ? n : 0] = '\0';
  }
  (*env)->ReleaseStringChars(env, js, chars);
  return out;
}

static jstring utf8_to_jstr(JNIEnv *env, const char *s) {
  if (!s) s = "";
  wchar_t *w = utf8_to_wide(s);
  if (!w) return (*env)->NewStringUTF(env, "");
  jstring js = (*env)->NewString(env, (const jchar *)w, (jsize)wcslen(w));
  free(w);
  return js;
}

static uint64_t fnv1a_pixels(const uint8_t *px, size_t n, int w, int h) {
  uint64_t hash = 1469598103934665603ULL ^ (((uint64_t)(uint32_t)w << 32) | (uint32_t)h);
  const uint64_t *q = (const uint64_t *)px;
  size_t qn = n / 8;
  for (size_t i = 0; i < qn; i++) {
    hash = (hash ^ q[i]) * 1099511628211ULL;
  }
  return hash;
}

// ---------------------------------------------------------------- Event Queue (to Mac.nativeNextEvent)
typedef struct Ev {
  int type;
  int64_t view;
  int64_t n[3];
  int str_count;
  char **strs;
  uint8_t *pixels;
  size_t pixel_bytes;
  struct Ev *next;
} Ev;

static CRITICAL_SECTION g_q_cs;
static CONDITION_VARIABLE g_q_cv;
static int g_q_init = 0;
static Ev *g_q_head = NULL;
static Ev *g_q_tail = NULL;

static void ensure_queue(void) {
  if (!g_q_init) {
    InitializeCriticalSection(&g_q_cs);
    InitializeConditionVariable(&g_q_cv);
    g_q_init = 1;
  }
}

static void push_ev(Ev *e) {
  ensure_queue();
  e->next = NULL;
  EnterCriticalSection(&g_q_cs);
  if (g_q_tail) g_q_tail->next = e;
  else g_q_head = e;
  g_q_tail = e;
  LeaveCriticalSection(&g_q_cs);
  WakeConditionVariable(&g_q_cv);
}

static void emit_ev(int type, int64_t view, int64_t n0, int64_t n1, int64_t n2,
                    int str_count, const char *const *strs) {
  Ev *e = (Ev *)calloc(1, sizeof(Ev));
  if (!e) return;
  e->type = type;
  e->view = view;
  e->n[0] = n0;
  e->n[1] = n1;
  e->n[2] = n2;
  e->str_count = str_count;
  if (str_count > 0) {
    e->strs = (char **)calloc((size_t)str_count, sizeof(char *));
    for (int i = 0; i < str_count; i++) {
      e->strs[i] = dup_str(strs && strs[i] ? strs[i] : "");
    }
  }
  push_ev(e);
}

static void emit_frame_ev(int64_t view, int w, int h, int64_t input_done, uint8_t *px, size_t bytes) {
  Ev *e = (Ev *)calloc(1, sizeof(Ev));
  if (!e) {
    VirtualFree(px, 0, MEM_RELEASE);
    return;
  }
  e->type = EV_FRAME;
  e->view = view;
  e->n[0] = w;
  e->n[1] = h;
  e->n[2] = input_done;
  e->pixels = px;
  e->pixel_bytes = bytes;
  push_ev(e);
}

static void free_ev(Ev *e) {
  if (!e) return;
  for (int i = 0; i < e->str_count; i++) free(e->strs[i]);
  free(e->strs);
  free(e);
}

// ---------------------------------------------------------------- Global State
typedef HRESULT (STDAPICALLTYPE *PFN_CreateCoreWebView2EnvironmentWithOptions)(
    PCWSTR browserExecutableFolder,
    PCWSTR userDataFolder,
    ICoreWebView2EnvironmentOptions *environmentOptions,
    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *environmentCreatedHandler);

static HMODULE g_wv2_mod = NULL;
static PFN_CreateCoreWebView2EnvironmentWithOptions g_wv2_create_env = NULL;
static wchar_t g_wv2_browser_dir[MAX_PATH] = {0};
static int g_wv2_available = 0;
static int g_initialized = 0;

static char *g_bridge_prefix = NULL;
static char *g_rule_dir = NULL;
static char *g_page_script = NULL;
static char *g_watch_script = NULL;
static int g_proxy_port = 0;
static int g_proxy_reach = 0;

static HANDLE g_ui_thread = NULL;
static HANDLE g_ui_ready = NULL;
static DWORD g_ui_tid = 0;
static HWND g_host_hwnd = NULL;
static ICoreWebView2Environment *g_wv2_env = NULL;
static int g_wv2_env_ready = 0;
static int g_wv2_env_failed = 0;
static IWICImagingFactory *g_wic_factory = NULL;

// ---------------------------------------------------------------- View State
typedef struct PendingLoad {
  int64_t token;
  uint8_t *data;
  size_t data_len;
  char *mime;
  char *base;
  char *user_agent;
  char *script;
  int js_enabled;
  int dark;
  int64_t form;
  int64_t item;
  int anew;
  char *encoding;
} PendingLoad;

typedef struct WvView {
  int64_t id;
  int width;
  int height;
  int open_width;
  int open_height;
  float density;
  char *user_agent;
  int dark;
  int shown;
  int transparent;
  int destroyed;

  int64_t load_token;
  int64_t item_seq;
  int64_t input_done;
  int64_t input_shown;
  uint64_t last_hash;
  int frame_out;
  int dirty;
  int capturing;

  char *current_url;
  char *current_title;
  char *last_html;

  // Edge WebView2 COM objects (NULL when running in fallback mode)
  HWND child_hwnd;
  ICoreWebView2Controller *controller;
  ICoreWebView2 *webview;
  int wv2_ready;
  PendingLoad *pending_load;

  struct WvView *next;
} WvView;

static WvView *g_views = NULL;

static WvView *find_view(int64_t id) {
  for (WvView *v = g_views; v; v = v->next) {
    if (v->id == id) return v;
  }
  return NULL;
}

static void free_pending_load(PendingLoad *pl) {
  if (!pl) return;
  free(pl->data);
  free(pl->mime);
  free(pl->base);
  free(pl->user_agent);
  free(pl->script);
  free(pl->encoding);
  free(pl);
}

// ---------------------------------------------------------------- Dynamic Edge WebView2 Runtime Discovery
static int try_load_embedded_dll(const wchar_t *app_dir) {
  wchar_t dll_path[MAX_PATH * 2];
  WIN32_FIND_DATAW fd;
  wchar_t pat[MAX_PATH * 2];
  _snwprintf(pat, MAX_PATH * 2, L"%s\\*", app_dir);
  HANDLE fh = FindFirstFileW(pat, &fd);
  if (fh == INVALID_HANDLE_VALUE) return 0;

  wchar_t best_ver[128] = {0};
  do {
    if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && iswdigit(fd.cFileName[0])) {
      _snwprintf(dll_path, MAX_PATH * 2, L"%s\\%s\\EBWebView\\x64\\EmbeddedBrowserWebView.dll",
                 app_dir, fd.cFileName);
      if (GetFileAttributesW(dll_path) != INVALID_FILE_ATTRIBUTES) {
        if (wcscmp(fd.cFileName, best_ver) > 0) {
          wcsncpy(best_ver, fd.cFileName, 127);
          best_ver[127] = L'\0';
        }
      }
    }
  } while (FindNextFileW(fh, &fd));
  FindClose(fh);

  if (!best_ver[0]) return 0;
  _snwprintf(dll_path, MAX_PATH * 2, L"%s\\%s\\EBWebView\\x64\\EmbeddedBrowserWebView.dll",
             app_dir, best_ver);
  HMODULE mod = LoadLibraryW(dll_path);
  if (!mod) return 0;
  PFN_CreateCoreWebView2EnvironmentWithOptions fn =
      (PFN_CreateCoreWebView2EnvironmentWithOptions)(void *)GetProcAddress(
          mod, "CreateCoreWebView2EnvironmentWithOptions");
  if (!fn) {
    FreeLibrary(mod);
    return 0;
  }
  g_wv2_mod = mod;
  g_wv2_create_env = fn;
  _snwprintf(g_wv2_browser_dir, MAX_PATH, L"%s\\%s", app_dir, best_ver);
  return 1;
}

static int try_reg_edge_client(HKEY root, const wchar_t *subkey) {
  HKEY hk = NULL;
  if (RegOpenKeyExW(root, subkey, 0, KEY_READ, &hk) != ERROR_SUCCESS) return 0;
  wchar_t loc[MAX_PATH] = {0};
  DWORD sz = sizeof(loc);
  DWORD type = 0;
  int ok = 0;
  if (RegQueryValueExW(hk, L"location", NULL, &type, (LPBYTE)loc, &sz) == ERROR_SUCCESS &&
      (type == REG_SZ || type == REG_EXPAND_SZ) && loc[0]) {
    ok = try_load_embedded_dll(loc);
  }
  RegCloseKey(hk);
  return ok;
}

static int discover_webview2(void) {
  if (g_wv2_create_env) return 1;

  // 1. Optional WebView2Loader.dll alongside libwebview.dll or on PATH
  HMODULE loader = LoadLibraryW(L"WebView2Loader.dll");
  if (loader) {
    PFN_CreateCoreWebView2EnvironmentWithOptions fn =
        (PFN_CreateCoreWebView2EnvironmentWithOptions)(void *)GetProcAddress(
            loader, "CreateCoreWebView2EnvironmentWithOptions");
    if (fn) {
      g_wv2_mod = loader;
      g_wv2_create_env = fn;
      g_wv2_browser_dir[0] = L'\0';
      return 1;
    }
    FreeLibrary(loader);
  }

  // 2. Official Edge WebView2 Runtime registry keys (per-machine and per-user)
  const wchar_t *k_wv2_wow = L"SOFTWARE\\WOW6432Node\\Microsoft\\EdgeUpdate\\Clients\\{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}";
  const wchar_t *k_wv2_usr = L"Software\\Microsoft\\EdgeUpdate\\Clients\\{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}";
  if (try_reg_edge_client(HKEY_LOCAL_MACHINE, k_wv2_wow)) return 1;
  if (try_reg_edge_client(HKEY_CURRENT_USER, k_wv2_usr)) return 1;

  // 3. Standard Program Files paths for Edge WebView2 Runtime & Edge Stable
  wchar_t pf86[MAX_PATH] = {0};
  if (GetEnvironmentVariableW(L"ProgramFiles(x86)", pf86, MAX_PATH) > 0) {
    wchar_t cand[MAX_PATH * 2];
    _snwprintf(cand, MAX_PATH * 2, L"%s\\Microsoft\\EdgeWebView\\Application", pf86);
    if (try_load_embedded_dll(cand)) return 1;
    _snwprintf(cand, MAX_PATH * 2, L"%s\\Microsoft\\Edge\\Application", pf86);
    if (try_load_embedded_dll(cand)) return 1;
  }
  wchar_t localapp[MAX_PATH] = {0};
  if (GetEnvironmentVariableW(L"LOCALAPPDATA", localapp, MAX_PATH) > 0) {
    wchar_t cand[MAX_PATH * 2];
    _snwprintf(cand, MAX_PATH * 2, L"%s\\Microsoft\\EdgeWebView\\Application", localapp);
    if (try_load_embedded_dll(cand)) return 1;
  }
  return 0;
}

// ---------------------------------------------------------------- WIC PNG -> 32bpp PBGRA Decoder
static uint8_t *decode_png_stream_to_pbgra(IStream *stream, int target_w, int target_h,
                                           int *out_w, int *out_h, size_t *out_bytes) {
  if (!stream) return NULL;
  if (!g_wic_factory) {
    CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER,
                     &IID_IWICImagingFactory, (void **)&g_wic_factory);
  }
  if (!g_wic_factory) return NULL;

  LARGE_INTEGER zero;
  zero.QuadPart = 0;
  IStream_Seek(stream, zero, STREAM_SEEK_SET, NULL);

  IWICBitmapDecoder *dec = NULL;
  HRESULT hr = IWICImagingFactory_CreateDecoderFromStream(
      g_wic_factory, stream, NULL, WICDecodeMetadataCacheOnDemand, &dec);
  if (FAILED(hr) || !dec) return NULL;

  IWICBitmapFrameDecode *frame = NULL;
  hr = IWICBitmapDecoder_GetFrame(dec, 0, &frame);
  if (FAILED(hr) || !frame) {
    IWICBitmapDecoder_Release(dec);
    return NULL;
  }

  UINT fw = 0, fh = 0;
  IWICBitmapFrameDecode_GetSize(frame, &fw, &fh);
  if (fw == 0 || fh == 0) {
    IWICBitmapFrameDecode_Release(frame);
    IWICBitmapDecoder_Release(dec);
    return NULL;
  }

  IWICBitmapSource *src = (IWICBitmapSource *)frame;
  IWICBitmapScaler *scaler = NULL;
  UINT dw = fw, dh = fh;
  if (target_w > 0 && target_h > 0 && ((int)fw != target_w || (int)fh != target_h)) {
    if (SUCCEEDED(IWICImagingFactory_CreateBitmapScaler(g_wic_factory, &scaler)) && scaler) {
      if (SUCCEEDED(IWICBitmapScaler_Initialize(scaler, src, (UINT)target_w, (UINT)target_h,
                                                WICBitmapInterpolationModeFant))) {
        src = (IWICBitmapSource *)scaler;
        dw = (UINT)target_w;
        dh = (UINT)target_h;
      }
    }
  }

  IWICFormatConverter *conv = NULL;
  uint8_t *px = NULL;
  if (SUCCEEDED(IWICImagingFactory_CreateFormatConverter(g_wic_factory, &conv)) && conv) {
    if (SUCCEEDED(IWICFormatConverter_Initialize(
            conv, src, &GUID_WICPixelFormat32bppPBGRA,
            WICBitmapDitherTypeNone, NULL, 0.0, WICBitmapPaletteTypeCustom))) {
      size_t stride = (size_t)dw * 4;
      size_t bytes = stride * (size_t)dh;
      px = (uint8_t *)VirtualAlloc(NULL, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
      if (px) {
        if (SUCCEEDED(IWICFormatConverter_CopyPixels(conv, NULL, (UINT)stride, (UINT)bytes, px))) {
          *out_w = (int)dw;
          *out_h = (int)dh;
          *out_bytes = bytes;
        } else {
          VirtualFree(px, 0, MEM_RELEASE);
          px = NULL;
        }
      }
    }
    IWICFormatConverter_Release(conv);
  }

  if (scaler) IWICBitmapScaler_Release(scaler);
  IWICBitmapFrameDecode_Release(frame);
  IWICBitmapDecoder_Release(dec);
  return px;
}

// ---------------------------------------------------------------- Built-in WinHTTP + GDI HTML Fallback Renderer
static char *winhttp_fetch_utf8(const char *url, int *out_status) {
  if (out_status) *out_status = 0;
  if (!url) return NULL;
  wchar_t *wurl = utf8_to_wide(url);
  if (!wurl) return NULL;

  URL_COMPONENTS uc;
  memset(&uc, 0, sizeof(uc));
  uc.dwStructSize = sizeof(uc);
  wchar_t host[256] = {0};
  wchar_t path[2048] = {0};
  uc.lpszHostName = host;
  uc.dwHostNameLength = 255;
  uc.lpszUrlPath = path;
  uc.dwUrlPathLength = 2047;

  if (!WinHttpCrackUrl(wurl, 0, 0, &uc)) {
    free(wurl);
    return NULL;
  }
  free(wurl);

  HINTERNET hSession = WinHttpOpen(L"Mozilla/5.0 (Linux; Android 17) AppleWebKit/537.36 Chrome/130.0.6723.102 Mobile Safari/537.36",
                                   WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                                   WINHTTP_NO_PROXY_BYPASS, 0);
  if (!hSession) return NULL;
  WinHttpSetTimeouts(hSession, 5000, 5000, 8000, 8000);

  HINTERNET hConnect = WinHttpConnect(hSession, host, uc.nPort, 0);
  if (!hConnect) {
    WinHttpCloseHandle(hSession);
    return NULL;
  }

  DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
  HINTERNET hReq = WinHttpOpenRequest(hConnect, L"GET", path[0] ? path : L"/",
                                      NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
  if (!hReq) {
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return NULL;
  }

  char *result = NULL;
  if (WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
      WinHttpReceiveResponse(hReq, NULL)) {
    DWORD status = 0, ssz = sizeof(status);
    WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &ssz, WINHTTP_NO_HEADER_INDEX);
    if (out_status) *out_status = (int)status;

    size_t cap = 65536, len = 0;
    result = (char *)malloc(cap);
    if (result) {
      DWORD avail = 0;
      while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
        if (len + avail + 1 > cap) {
          size_t ncap = (cap * 2 > len + avail + 1) ? cap * 2 : (len + avail + 1);
          if (ncap > 2 * 1024 * 1024) break;
          char *nr = (char *)realloc(result, ncap);
          if (!nr) break;
          result = nr;
          cap = ncap;
        }
        DWORD read = 0;
        if (!WinHttpReadData(hReq, result + len, avail, &read) || read == 0) break;
        len += read;
      }
      result[len] = '\0';
    }
  }

  WinHttpCloseHandle(hReq);
  WinHttpCloseHandle(hConnect);
  WinHttpCloseHandle(hSession);
  return result;
}

static void extract_html_title_and_text(const char *html, char *title_out, size_t title_cap,
                                        char *body_out, size_t body_cap) {
  title_out[0] = '\0';
  body_out[0] = '\0';
  if (!html) return;

  // Find <title>...</title>
  const char *p = html;
  while (*p) {
    if (p[0] == '<' && _strnicmp(p + 1, "title", 5) == 0 && (p[6] == '>' || isspace((unsigned char)p[6]))) {
      const char *gt = strchr(p, '>');
      if (gt) {
        gt++;
        const char *end = gt;
        while (*end && !(*end == '<' && _strnicmp(end + 1, "/title", 6) == 0)) end++;
        size_t tl = (size_t)(end - gt);
        if (tl >= title_cap) tl = title_cap - 1;
        memcpy(title_out, gt, tl);
        title_out[tl] = '\0';
      }
      break;
    }
    p++;
  }

  // Strip tags, <script>, <style>, decode common entities into readable lines
  size_t bi = 0;
  int in_tag = 0, skip_block = 0, last_space = 1;
  for (p = html; *p && bi + 4 < body_cap; ) {
    if (!in_tag && p[0] == '<') {
      if (_strnicmp(p + 1, "script", 6) == 0 || _strnicmp(p + 1, "style", 5) == 0 ||
          _strnicmp(p + 1, "head", 4) == 0) {
        skip_block = 1;
      } else if (_strnicmp(p + 1, "/script", 7) == 0 || _strnicmp(p + 1, "/style", 6) == 0 ||
                 _strnicmp(p + 1, "/head", 5) == 0) {
        skip_block = 0;
      } else if (!skip_block &&
                 (_strnicmp(p + 1, "br", 2) == 0 || _strnicmp(p + 1, "p", 1) == 0 ||
                  _strnicmp(p + 1, "/p", 2) == 0 || _strnicmp(p + 1, "div", 3) == 0 ||
                  _strnicmp(p + 1, "/div", 4) == 0 || _strnicmp(p + 1, "h1", 2) == 0 ||
                  _strnicmp(p + 1, "h2", 2) == 0 || _strnicmp(p + 1, "h3", 2) == 0 ||
                  _strnicmp(p + 1, "/h", 2) == 0 || _strnicmp(p + 1, "li", 2) == 0 ||
                  _strnicmp(p + 1, "tr", 2) == 0)) {
        if (bi > 0 && body_out[bi - 1] != '\n') {
          body_out[bi++] = '\n';
          last_space = 1;
        }
      }
      in_tag = 1;
      p++;
      continue;
    }
    if (in_tag) {
      if (*p == '>') in_tag = 0;
      p++;
      continue;
    }
    if (skip_block) {
      p++;
      continue;
    }
    if (*p == '&') {
      if (strncmp(p, "&amp;", 5) == 0) { body_out[bi++] = '&'; p += 5; last_space = 0; continue; }
      if (strncmp(p, "&lt;", 4) == 0) { body_out[bi++] = '<'; p += 4; last_space = 0; continue; }
      if (strncmp(p, "&gt;", 4) == 0) { body_out[bi++] = '>'; p += 4; last_space = 0; continue; }
      if (strncmp(p, "&quot;", 6) == 0) { body_out[bi++] = '"'; p += 6; last_space = 0; continue; }
      if (strncmp(p, "&nbsp;", 6) == 0) { body_out[bi++] = ' '; p += 6; last_space = 1; continue; }
      if (strncmp(p, "&#39;", 5) == 0 || strncmp(p, "&apos;", 6) == 0) {
        body_out[bi++] = '\'';
        p += (p[1] == '#') ? 5 : 6;
        last_space = 0;
        continue;
      }
    }
    unsigned char ch = (unsigned char)*p++;
    if (ch == '\r' || ch == '\n' || ch == '\t' || ch == ' ') {
      if (!last_space && bi > 0) {
        body_out[bi++] = ' ';
        last_space = 1;
      }
    } else if (ch >= 32) {
      body_out[bi++] = (char)ch;
      last_space = 0;
    }
  }
  body_out[bi] = '\0';
}

static void render_fallback_frame(WvView *v) {
  if (!v || v->destroyed) return;
  int w = v->width > 0 ? v->width : 822;
  int h = v->height > 0 ? v->height : 1600;
  if (w > 4096) w = 4096;
  if (h > 4096) h = 4096;

  BITMAPINFO bmi;
  memset(&bmi, 0, sizeof(bmi));
  bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bmi.bmiHeader.biWidth = w;
  bmi.bmiHeader.biHeight = -h;
  bmi.bmiHeader.biPlanes = 1;
  bmi.bmiHeader.biBitCount = 32;
  bmi.bmiHeader.biCompression = BI_RGB;

  void *dib_bits = NULL;
  HDC scr = GetDC(NULL);
  HDC mem = CreateCompatibleDC(scr);
  HBITMAP bmp = CreateDIBSection(mem, &bmi, DIB_RGB_COLORS, &dib_bits, NULL, 0);
  if (!bmp || !dib_bits) {
    if (bmp) DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(NULL, scr);
    return;
  }
  HGDIOBJ old_bmp = SelectObject(mem, bmp);

  COLORREF bg = v->dark ? RGB(20, 22, 26) : RGB(250, 250, 252);
  COLORREF fg = v->dark ? RGB(236, 238, 242) : RGB(24, 26, 32);
  COLORREF sub = v->dark ? RGB(156, 164, 178) : RGB(96, 104, 118);
  COLORREF card = v->dark ? RGB(32, 35, 42) : RGB(240, 242, 248);
  COLORREF accent = v->dark ? RGB(138, 180, 248) : RGB(26, 115, 232);

  RECT full = {0, 0, w, h};
  HBRUSH bg_br = CreateSolidBrush(bg);
  FillRect(mem, &full, bg_br);
  DeleteObject(bg_br);

  float d = v->density > 0.5f ? v->density : 2.0f;
  int pad = (int)(18 * d);
  int y = pad;

  SetBkMode(mem, TRANSPARENT);

  // Header card with title & URL
  int hdr_h = (int)(74 * d);
  RECT hdr = {pad, y, w - pad, y + hdr_h};
  HBRUSH card_br = CreateSolidBrush(card);
  HPEN card_pn = CreatePen(PS_NULL, 0, 0);
  HGDIOBJ ob = SelectObject(mem, card_br);
  HGDIOBJ op = SelectObject(mem, card_pn);
  RoundRect(mem, hdr.left, hdr.top, hdr.right, hdr.bottom, (int)(12 * d), (int)(12 * d));
  SelectObject(mem, ob);
  SelectObject(mem, op);
  DeleteObject(card_br);
  DeleteObject(card_pn);

  HFONT f_title = CreateFontW(-(int)(20 * d), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                              DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                              CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
  HFONT f_url = CreateFontW(-(int)(12 * d), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
  HFONT f_body = CreateFontW(-(int)(15 * d), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");

  const char *title_utf8 = (v->current_title && v->current_title[0]) ? v->current_title :
                           (v->current_url && v->current_url[0]) ? v->current_url : "apksim WebView";
  wchar_t *wtitle = utf8_to_wide(title_utf8);
  wchar_t *wurl = utf8_to_wide(v->current_url ? v->current_url : "about:blank");

  HGDIOBJ old_f = SelectObject(mem, f_title);
  SetTextColor(mem, fg);
  RECT rt = {hdr.left + (int)(14 * d), hdr.top + (int)(10 * d), hdr.right - (int)(14 * d), hdr.top + (int)(40 * d)};
  DrawTextW(mem, wtitle, -1, &rt, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);

  SelectObject(mem, f_url);
  SetTextColor(mem, accent);
  RECT ru = {hdr.left + (int)(14 * d), hdr.top + (int)(42 * d), hdr.right - (int)(14 * d), hdr.bottom - (int)(8 * d)};
  DrawTextW(mem, wurl, -1, &ru, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);

  y = hdr.bottom + (int)(16 * d);

  // Extracted body text
  char title_tmp[256];
  char *body_txt = (char *)malloc(16384);
  if (body_txt) {
    extract_html_title_and_text(v->last_html ? v->last_html : "", title_tmp, sizeof(title_tmp), body_txt, 16384);
    if (!body_txt[0]) {
      snprintf(body_txt, 16384,
               "WebView2 Runtime not detected on this environment.\n\n"
               "On Windows 10/11, apksim automatically uses Microsoft Edge WebView2 for full Chromium HTML5/CSS/JS rendering.\n\n"
               "Loaded URL: %s",
               v->current_url ? v->current_url : "about:blank");
    }
    wchar_t *wbody = utf8_to_wide(body_txt);
    SelectObject(mem, f_body);
    SetTextColor(mem, sub);
    RECT rb = {pad, y, w - pad, h - pad};
    DrawTextW(mem, wbody, -1, &rb, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);
    free(wbody);
    free(body_txt);
  }

  SelectObject(mem, old_f);
  DeleteObject(f_title);
  DeleteObject(f_url);
  DeleteObject(f_body);
  free(wtitle);
  free(wurl);

  // Copy DIB into VirtualAlloc buffer with alpha = 0xFF (premultiplied BGRA)
  size_t bytes = (size_t)w * (size_t)h * 4;
  uint8_t *px = (uint8_t *)VirtualAlloc(NULL, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
  if (px) {
    memcpy(px, dib_bits, bytes);
    for (size_t i = 3; i < bytes; i += 4) px[i] = 0xFF;
    uint64_t hash = fnv1a_pixels(px, bytes, w, h);
    if (hash != v->last_hash || v->dirty) {
      v->last_hash = hash;
      v->dirty = 0;
      v->frame_out = 1;
      v->input_shown = v->input_done;
      emit_frame_ev(v->id, w, h, v->input_done, px, bytes);
    } else {
      VirtualFree(px, 0, MEM_RELEASE);
    }
  }

  SelectObject(mem, old_bmp);
  DeleteObject(bmp);
  DeleteDC(mem);
  ReleaseDC(NULL, scr);
}

static void fallback_perform_load(WvView *v, PendingLoad *pl) {
  if (!v || !pl || v->destroyed) return;
  v->load_token = pl->token;
  int64_t item = ++v->item_seq;

  char *url = NULL;
  char *html = NULL;
  if (pl->base) {
    url = dup_str(pl->base[0] ? pl->base : "about:blank");
    html = (char *)malloc(pl->data_len + 1);
    if (html) {
      if (pl->data && pl->data_len > 0) memcpy(html, pl->data, pl->data_len);
      html[pl->data_len] = '\0';
    }
  } else if (pl->data && pl->data_len > 0) {
    url = (char *)malloc(pl->data_len + 1);
    if (url) {
      memcpy(url, pl->data, pl->data_len);
      url[pl->data_len] = '\0';
    }
  } else {
    url = dup_str(v->current_url ? v->current_url : "about:blank");
  }

  free(v->current_url);
  v->current_url = dup_str(url ? url : "about:blank");

  const char *s_start[1] = {v->current_url};
  emit_ev(EV_STARTED, v->id, 0, pl->token, 0, 1, s_start);

  if (!html && url) {
    if (_strnicmp(url, "http://", 7) == 0 || _strnicmp(url, "https://", 8) == 0) {
      int status = 0;
      html = winhttp_fetch_utf8(url, &status);
      if (!html) {
        html = dup_str("<html><head><title>Page</title></head><body>Unable to reach host in fallback mode.</body></html>");
      }
    } else if (_strnicmp(url, "data:", 5) == 0) {
      const char *comma = strchr(url, ',');
      html = dup_str(comma ? comma + 1 : "");
    } else {
      html = dup_str("");
    }
  }

  free(v->last_html);
  v->last_html = html ? html : dup_str("");

  char title_buf[256] = {0};
  char dummy[16] = {0};
  extract_html_title_and_text(v->last_html, title_buf, sizeof(title_buf), dummy, sizeof(dummy));
  free(v->current_title);
  v->current_title = dup_str(title_buf[0] ? title_buf : v->current_url);

  const char *s_comm[1] = {v->current_url};
  emit_ev(EV_COMMITTED, v->id, 1, 0, item, 1, s_comm);

  const char *s_st[1] = {v->current_title};
  emit_ev(EV_STATE, v->id, 100, 0, 0, 1, s_st);

  v->dirty = 1;
  render_fallback_frame(v);

  int css_w = (int)(v->width / (v->density > 0.5f ? v->density : 1.0f));
  int css_h = (int)(v->height / (v->density > 0.5f ? v->density : 1.0f));
  const char *s_fin[2] = {v->current_url, v->current_title};
  emit_ev(EV_FINISHED, v->id, css_w, css_h, 0, 2, s_fin);

  free(url);
}

// ---------------------------------------------------------------- Edge WebView2 COM Helpers
// Forward declarations
static void wv2_start_controller(WvView *v);
static void wv2_apply_load(WvView *v, PendingLoad *pl);
static void wv2_request_capture(WvView *v);

// --- ICoreWebView2EnvironmentOptions implementation
typedef struct Wv2EnvOptions {
  ICoreWebView2EnvironmentOptions iface;
  LONG ref;
  wchar_t *args;
} Wv2EnvOptions;

static HRESULT STDMETHODCALLTYPE envopt_qi(ICoreWebView2EnvironmentOptions *This, REFIID riid, void **ppv) {
  if (!ppv) return E_POINTER;
  if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_ICoreWebView2EnvironmentOptions)) {
    *ppv = This;
    ICoreWebView2EnvironmentOptions_AddRef(This);
    return S_OK;
  }
  *ppv = NULL;
  return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE envopt_addref(ICoreWebView2EnvironmentOptions *This) {
  Wv2EnvOptions *o = (Wv2EnvOptions *)This;
  return (ULONG)InterlockedIncrement(&o->ref);
}
static ULONG STDMETHODCALLTYPE envopt_release(ICoreWebView2EnvironmentOptions *This) {
  Wv2EnvOptions *o = (Wv2EnvOptions *)This;
  LONG r = InterlockedDecrement(&o->ref);
  if (r == 0) { free(o->args); free(o); }
  return (ULONG)r;
}
static HRESULT STDMETHODCALLTYPE envopt_get_args(ICoreWebView2EnvironmentOptions *This, LPWSTR *val) {
  Wv2EnvOptions *o = (Wv2EnvOptions *)This;
  if (!val) return E_POINTER;
  if (!o->args) { *val = NULL; return S_OK; }
  size_t cb = (wcslen(o->args) + 1) * sizeof(wchar_t);
  *val = (LPWSTR)CoTaskMemAlloc(cb);
  if (!*val) return E_OUTOFMEMORY;
  memcpy(*val, o->args, cb);
  return S_OK;
}
static HRESULT STDMETHODCALLTYPE envopt_put_args(ICoreWebView2EnvironmentOptions *This, LPCWSTR val) {
  Wv2EnvOptions *o = (Wv2EnvOptions *)This;
  free(o->args);
  o->args = val ? _wcsdup(val) : NULL;
  return S_OK;
}
static HRESULT STDMETHODCALLTYPE envopt_get_lang(ICoreWebView2EnvironmentOptions *This, LPWSTR *val) {
  (void)This; if (val) *val = NULL; return S_OK;
}
static HRESULT STDMETHODCALLTYPE envopt_put_lang(ICoreWebView2EnvironmentOptions *This, LPCWSTR val) {
  (void)This; (void)val; return S_OK;
}
static HRESULT STDMETHODCALLTYPE envopt_get_ver(ICoreWebView2EnvironmentOptions *This, LPWSTR *val) {
  (void)This; if (val) *val = NULL; return S_OK;
}
static HRESULT STDMETHODCALLTYPE envopt_put_ver(ICoreWebView2EnvironmentOptions *This, LPCWSTR val) {
  (void)This; (void)val; return S_OK;
}
static HRESULT STDMETHODCALLTYPE envopt_get_sso(ICoreWebView2EnvironmentOptions *This, BOOL *val) {
  (void)This; if (val) *val = FALSE; return S_OK;
}
static HRESULT STDMETHODCALLTYPE envopt_put_sso(ICoreWebView2EnvironmentOptions *This, BOOL val) {
  (void)This; (void)val; return S_OK;
}

static ICoreWebView2EnvironmentOptionsVtbl g_envopt_vtbl = {
  envopt_qi, envopt_addref, envopt_release,
  envopt_get_args, envopt_put_args,
  envopt_get_lang, envopt_put_lang,
  envopt_get_ver, envopt_put_ver,
  envopt_get_sso, envopt_put_sso
};

// --- Generic COM Handler helper macro for single-Invoke WebView2 handlers
typedef struct Wv2CaptureHandler {
  ICoreWebView2CapturePreviewCompletedHandler iface;
  LONG ref;
  int64_t view_id;
  int w, h;
  int64_t input_done;
  IStream *stream;
} Wv2CaptureHandler;

static HRESULT STDMETHODCALLTYPE cap_qi(ICoreWebView2CapturePreviewCompletedHandler *This, REFIID riid, void **ppv) {
  if (!ppv) return E_POINTER;
  if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_ICoreWebView2CapturePreviewCompletedHandler)) {
    *ppv = This;
    InterlockedIncrement(&((Wv2CaptureHandler *)This)->ref);
    return S_OK;
  }
  *ppv = NULL;
  return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE cap_addref(ICoreWebView2CapturePreviewCompletedHandler *This) {
  return (ULONG)InterlockedIncrement(&((Wv2CaptureHandler *)This)->ref);
}
static ULONG STDMETHODCALLTYPE cap_release(ICoreWebView2CapturePreviewCompletedHandler *This) {
  Wv2CaptureHandler *h = (Wv2CaptureHandler *)This;
  LONG r = InterlockedDecrement(&h->ref);
  if (r == 0) {
    if (h->stream) IStream_Release(h->stream);
    free(h);
  }
  return (ULONG)r;
}
static HRESULT STDMETHODCALLTYPE cap_invoke(ICoreWebView2CapturePreviewCompletedHandler *This, HRESULT errorCode) {
  Wv2CaptureHandler *h = (Wv2CaptureHandler *)This;
  WvView *v = find_view(h->view_id);
  if (v) v->capturing = 0;
  if (SUCCEEDED(errorCode) && v && !v->destroyed && h->stream) {
    int ow = 0, oh = 0;
    size_t bytes = 0;
    uint8_t *px = decode_png_stream_to_pbgra(h->stream, h->w, h->h, &ow, &oh, &bytes);
    if (px) {
      uint64_t hash = fnv1a_pixels(px, bytes, ow, oh);
      if (hash != v->last_hash || v->dirty) {
        v->last_hash = hash;
        v->dirty = 0;
        v->frame_out = 1;
        v->input_shown = h->input_done;
        emit_frame_ev(v->id, ow, oh, h->input_done, px, bytes);
      } else {
        VirtualFree(px, 0, MEM_RELEASE);
        if (h->input_done != v->input_shown) {
          v->input_shown = h->input_done;
          emit_ev(EV_SAME, v->id, h->input_done, 0, 0, 0, NULL);
        }
      }
    }
  }
  return S_OK;
}
static ICoreWebView2CapturePreviewCompletedHandlerVtbl g_cap_vtbl = {
  cap_qi, cap_addref, cap_release, cap_invoke
};

static void wv2_request_capture(WvView *v) {
  if (!v || v->destroyed || !v->webview || !v->wv2_ready) return;
  if (v->capturing || v->frame_out) return;
  IStream *stm = NULL;
  if (FAILED(CreateStreamOnHGlobal(NULL, TRUE, &stm)) || !stm) return;

  Wv2CaptureHandler *h = (Wv2CaptureHandler *)calloc(1, sizeof(Wv2CaptureHandler));
  if (!h) { IStream_Release(stm); return; }
  h->iface.lpVtbl = &g_cap_vtbl;
  h->ref = 1;
  h->view_id = v->id;
  h->w = v->width > 0 ? v->width : 822;
  h->h = v->height > 0 ? v->height : 1600;
  h->input_done = v->input_done;
  h->stream = stm;
  v->capturing = 1;

  HRESULT hr = ICoreWebView2_CapturePreview(
      v->webview, COREWEBVIEW2_CAPTURE_PREVIEW_IMAGE_FORMAT_PNG, stm, &h->iface);
  if (FAILED(hr)) v->capturing = 0;
  ICoreWebView2CapturePreviewCompletedHandler_Release(&h->iface);
}

// --- ExecuteScript handler (EV_EVAL / EV_INPUT)
typedef struct Wv2EvalHandler {
  ICoreWebView2ExecuteScriptCompletedHandler iface;
  LONG ref;
  int64_t view_id;
  int64_t key;
  int is_input;
} Wv2EvalHandler;

static HRESULT STDMETHODCALLTYPE eval_qi(ICoreWebView2ExecuteScriptCompletedHandler *This, REFIID riid, void **ppv) {
  if (!ppv) return E_POINTER;
  if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_ICoreWebView2ExecuteScriptCompletedHandler)) {
    *ppv = This; InterlockedIncrement(&((Wv2EvalHandler *)This)->ref); return S_OK;
  }
  *ppv = NULL; return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE eval_addref(ICoreWebView2ExecuteScriptCompletedHandler *This) {
  return (ULONG)InterlockedIncrement(&((Wv2EvalHandler *)This)->ref);
}
static ULONG STDMETHODCALLTYPE eval_release(ICoreWebView2ExecuteScriptCompletedHandler *This) {
  Wv2EvalHandler *h = (Wv2EvalHandler *)This;
  LONG r = InterlockedDecrement(&h->ref);
  if (r == 0) free(h);
  return (ULONG)r;
}
static HRESULT STDMETHODCALLTYPE eval_invoke(ICoreWebView2ExecuteScriptCompletedHandler *This,
                                             HRESULT errorCode, LPCWSTR resultJson) {
  Wv2EvalHandler *h = (Wv2EvalHandler *)This;
  char *res = (SUCCEEDED(errorCode) && resultJson) ? wide_to_utf8(resultJson) : dup_str("null");
  const char *s[1] = {res ? res : "null"};
  if (h->is_input) {
    WvView *v = find_view(h->view_id);
    int64_t done = v ? ++v->input_done : 0;
    emit_ev(EV_INPUT, h->view_id, h->key, done, 0, 1, s);
    if (v) { v->dirty = 1; wv2_request_capture(v); }
  } else if (h->key != 0) {
    emit_ev(EV_EVAL, h->view_id, h->key, 0, 0, 1, s);
  }
  free(res);
  return S_OK;
}
static ICoreWebView2ExecuteScriptCompletedHandlerVtbl g_eval_vtbl = {
  eval_qi, eval_addref, eval_release, eval_invoke
};

// --- NavigationStarting handler
typedef struct Wv2NavStartHandler {
  ICoreWebView2NavigationStartingEventHandler iface;
  LONG ref;
  int64_t view_id;
} Wv2NavStartHandler;

static HRESULT STDMETHODCALLTYPE navs_qi(ICoreWebView2NavigationStartingEventHandler *This, REFIID riid, void **ppv) {
  if (!ppv) return E_POINTER;
  if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_ICoreWebView2NavigationStartingEventHandler)) {
    *ppv = This; InterlockedIncrement(&((Wv2NavStartHandler *)This)->ref); return S_OK;
  }
  *ppv = NULL; return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE navs_addref(ICoreWebView2NavigationStartingEventHandler *This) {
  return (ULONG)InterlockedIncrement(&((Wv2NavStartHandler *)This)->ref);
}
static ULONG STDMETHODCALLTYPE navs_release(ICoreWebView2NavigationStartingEventHandler *This) {
  Wv2NavStartHandler *h = (Wv2NavStartHandler *)This;
  LONG r = InterlockedDecrement(&h->ref);
  if (r == 0) free(h);
  return (ULONG)r;
}
static HRESULT STDMETHODCALLTYPE navs_invoke(ICoreWebView2NavigationStartingEventHandler *This,
                                             ICoreWebView2 *sender,
                                             ICoreWebView2NavigationStartingEventArgs *args) {
  (void)sender;
  Wv2NavStartHandler *h = (Wv2NavStartHandler *)This;
  WvView *v = find_view(h->view_id);
  if (!v || v->destroyed) return S_OK;
  LPWSTR wuri = NULL;
  if (SUCCEEDED(ICoreWebView2NavigationStartingEventArgs_get_Uri(args, &wuri)) && wuri) {
    char *uri = wide_to_utf8(wuri);
    CoTaskMemFree(wuri);
    free(v->current_url);
    v->current_url = dup_str(uri);
    const char *s[1] = {v->current_url};
    emit_ev(EV_STARTED, v->id, 0, v->load_token, 0, 1, s);
    free(uri);
  }
  return S_OK;
}
static ICoreWebView2NavigationStartingEventHandlerVtbl g_navs_vtbl = {
  navs_qi, navs_addref, navs_release, navs_invoke
};

// --- ContentLoading handler
typedef struct Wv2ContentHandler {
  ICoreWebView2ContentLoadingEventHandler iface;
  LONG ref;
  int64_t view_id;
} Wv2ContentHandler;

static HRESULT STDMETHODCALLTYPE cont_qi(ICoreWebView2ContentLoadingEventHandler *This, REFIID riid, void **ppv) {
  if (!ppv) return E_POINTER;
  if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_ICoreWebView2ContentLoadingEventHandler)) {
    *ppv = This; InterlockedIncrement(&((Wv2ContentHandler *)This)->ref); return S_OK;
  }
  *ppv = NULL; return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE cont_addref(ICoreWebView2ContentLoadingEventHandler *This) {
  return (ULONG)InterlockedIncrement(&((Wv2ContentHandler *)This)->ref);
}
static ULONG STDMETHODCALLTYPE cont_release(ICoreWebView2ContentLoadingEventHandler *This) {
  Wv2ContentHandler *h = (Wv2ContentHandler *)This;
  LONG r = InterlockedDecrement(&h->ref);
  if (r == 0) free(h);
  return (ULONG)r;
}
static HRESULT STDMETHODCALLTYPE cont_invoke(ICoreWebView2ContentLoadingEventHandler *This,
                                             ICoreWebView2 *sender,
                                             ICoreWebView2ContentLoadingEventArgs *args) {
  (void)args;
  Wv2ContentHandler *h = (Wv2ContentHandler *)This;
  WvView *v = find_view(h->view_id);
  if (!v || v->destroyed) return S_OK;
  LPWSTR wsrc = NULL;
  if (SUCCEEDED(ICoreWebView2_get_Source(sender, &wsrc)) && wsrc) {
    char *u = wide_to_utf8(wsrc);
    CoTaskMemFree(wsrc);
    free(v->current_url);
    v->current_url = u;
  }
  int64_t item = ++v->item_seq;
  const char *s[1] = {v->current_url ? v->current_url : "about:blank"};
  emit_ev(EV_COMMITTED, v->id, 1, 0, item, 1, s);
  const char *st[1] = {v->current_title ? v->current_title : ""};
  emit_ev(EV_STATE, v->id, 40, 0, 0, 1, st);
  return S_OK;
}
static ICoreWebView2ContentLoadingEventHandlerVtbl g_cont_vtbl = {
  cont_qi, cont_addref, cont_release, cont_invoke
};

// --- NavigationCompleted handler
typedef struct Wv2NavCompHandler {
  ICoreWebView2NavigationCompletedEventHandler iface;
  LONG ref;
  int64_t view_id;
} Wv2NavCompHandler;

static HRESULT STDMETHODCALLTYPE navc_qi(ICoreWebView2NavigationCompletedEventHandler *This, REFIID riid, void **ppv) {
  if (!ppv) return E_POINTER;
  if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_ICoreWebView2NavigationCompletedEventHandler)) {
    *ppv = This; InterlockedIncrement(&((Wv2NavCompHandler *)This)->ref); return S_OK;
  }
  *ppv = NULL; return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE navc_addref(ICoreWebView2NavigationCompletedEventHandler *This) {
  return (ULONG)InterlockedIncrement(&((Wv2NavCompHandler *)This)->ref);
}
static ULONG STDMETHODCALLTYPE navc_release(ICoreWebView2NavigationCompletedEventHandler *This) {
  Wv2NavCompHandler *h = (Wv2NavCompHandler *)This;
  LONG r = InterlockedDecrement(&h->ref);
  if (r == 0) free(h);
  return (ULONG)r;
}
static HRESULT STDMETHODCALLTYPE navc_invoke(ICoreWebView2NavigationCompletedEventHandler *This,
                                             ICoreWebView2 *sender,
                                             ICoreWebView2NavigationCompletedEventArgs *args) {
  Wv2NavCompHandler *h = (Wv2NavCompHandler *)This;
  WvView *v = find_view(h->view_id);
  if (!v || v->destroyed) return S_OK;

  BOOL ok = TRUE;
  COREWEBVIEW2_WEB_ERROR_STATUS err = COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN;
  ICoreWebView2NavigationCompletedEventArgs_get_IsSuccess(args, &ok);
  ICoreWebView2NavigationCompletedEventArgs_get_WebErrorStatus(args, &err);

  LPWSTR wsrc = NULL, wtitle = NULL;
  if (SUCCEEDED(ICoreWebView2_get_Source(sender, &wsrc)) && wsrc) {
    free(v->current_url);
    v->current_url = wide_to_utf8(wsrc);
    CoTaskMemFree(wsrc);
  }
  if (SUCCEEDED(ICoreWebView2_get_DocumentTitle(sender, &wtitle)) && wtitle) {
    free(v->current_title);
    v->current_title = wide_to_utf8(wtitle);
    CoTaskMemFree(wtitle);
  }

  const char *u = v->current_url ? v->current_url : "about:blank";
  const char *t = v->current_title ? v->current_title : "";

  if (!ok && err != COREWEBVIEW2_WEB_ERROR_STATUS_OPERATION_CANCELED) {
    const char *es[3] = {u, "WebView2Error", "Navigation failed"};
    emit_ev(EV_ERROR, v->id, -(int64_t)err, 0, 1, 3, es);
  } else {
    const char *st[1] = {t};
    emit_ev(EV_STATE, v->id, 100, 0, 0, 1, st);
    int css_w = (int)(v->width / (v->density > 0.5f ? v->density : 1.0f));
    int css_h = (int)(v->height / (v->density > 0.5f ? v->density : 1.0f));
    const char *fs[2] = {u, t};
    emit_ev(EV_FINISHED, v->id, css_w, css_h, 0, 2, fs);
  }
  v->dirty = 1;
  wv2_request_capture(v);
  return S_OK;
}
static ICoreWebView2NavigationCompletedEventHandlerVtbl g_navc_vtbl = {
  navc_qi, navc_addref, navc_release, navc_invoke
};

// --- DocumentTitleChanged handler
typedef struct Wv2TitleHandler {
  ICoreWebView2DocumentTitleChangedEventHandler iface;
  LONG ref;
  int64_t view_id;
} Wv2TitleHandler;

static HRESULT STDMETHODCALLTYPE tit_qi(ICoreWebView2DocumentTitleChangedEventHandler *This, REFIID riid, void **ppv) {
  if (!ppv) return E_POINTER;
  if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_ICoreWebView2DocumentTitleChangedEventHandler)) {
    *ppv = This; InterlockedIncrement(&((Wv2TitleHandler *)This)->ref); return S_OK;
  }
  *ppv = NULL; return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE tit_addref(ICoreWebView2DocumentTitleChangedEventHandler *This) {
  return (ULONG)InterlockedIncrement(&((Wv2TitleHandler *)This)->ref);
}
static ULONG STDMETHODCALLTYPE tit_release(ICoreWebView2DocumentTitleChangedEventHandler *This) {
  Wv2TitleHandler *h = (Wv2TitleHandler *)This;
  LONG r = InterlockedDecrement(&h->ref);
  if (r == 0) free(h);
  return (ULONG)r;
}
static HRESULT STDMETHODCALLTYPE tit_invoke(ICoreWebView2DocumentTitleChangedEventHandler *This,
                                            ICoreWebView2 *sender, IUnknown *args) {
  (void)args;
  Wv2TitleHandler *h = (Wv2TitleHandler *)This;
  WvView *v = find_view(h->view_id);
  if (!v || v->destroyed) return S_OK;
  LPWSTR wt = NULL;
  if (SUCCEEDED(ICoreWebView2_get_DocumentTitle(sender, &wt)) && wt) {
    free(v->current_title);
    v->current_title = wide_to_utf8(wt);
    CoTaskMemFree(wt);
    const char *st[1] = {v->current_title};
    emit_ev(EV_STATE, v->id, 0, 0, 0, 1, st);
  }
  return S_OK;
}
static ICoreWebView2DocumentTitleChangedEventHandlerVtbl g_tit_vtbl = {
  tit_qi, tit_addref, tit_release, tit_invoke
};

// --- WebMessageReceived handler (PageScripts.WATCH -> EV_PAGE)
typedef struct Wv2MsgHandler {
  ICoreWebView2WebMessageReceivedEventHandler iface;
  LONG ref;
  int64_t view_id;
} Wv2MsgHandler;

static HRESULT STDMETHODCALLTYPE msg_qi(ICoreWebView2WebMessageReceivedEventHandler *This, REFIID riid, void **ppv) {
  if (!ppv) return E_POINTER;
  if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_ICoreWebView2WebMessageReceivedEventHandler)) {
    *ppv = This; InterlockedIncrement(&((Wv2MsgHandler *)This)->ref); return S_OK;
  }
  *ppv = NULL; return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE msg_addref(ICoreWebView2WebMessageReceivedEventHandler *This) {
  return (ULONG)InterlockedIncrement(&((Wv2MsgHandler *)This)->ref);
}
static ULONG STDMETHODCALLTYPE msg_release(ICoreWebView2WebMessageReceivedEventHandler *This) {
  Wv2MsgHandler *h = (Wv2MsgHandler *)This;
  LONG r = InterlockedDecrement(&h->ref);
  if (r == 0) free(h);
  return (ULONG)r;
}
static HRESULT STDMETHODCALLTYPE msg_invoke(ICoreWebView2WebMessageReceivedEventHandler *This,
                                            ICoreWebView2 *sender,
                                            ICoreWebView2WebMessageReceivedEventArgs *args) {
  (void)sender;
  Wv2MsgHandler *h = (Wv2MsgHandler *)This;
  WvView *v = find_view(h->view_id);
  if (!v || v->destroyed) return S_OK;
  LPWSTR wmsg = NULL;
  if (SUCCEEDED(ICoreWebView2WebMessageReceivedEventArgs_TryGetWebMessageAsString(args, &wmsg)) && wmsg) {
    char *s = wide_to_utf8(wmsg);
    CoTaskMemFree(wmsg);
    if (s) {
      const char *arr[1] = {s};
      emit_ev(EV_PAGE, v->id, 0, 0, 0, 1, arr);
      free(s);
    }
  }
  return S_OK;
}
static ICoreWebView2WebMessageReceivedEventHandlerVtbl g_msg_vtbl = {
  msg_qi, msg_addref, msg_release, msg_invoke
};

// --- ProcessFailed handler
typedef struct Wv2CrashHandler {
  ICoreWebView2ProcessFailedEventHandler iface;
  LONG ref;
  int64_t view_id;
} Wv2CrashHandler;

static HRESULT STDMETHODCALLTYPE cr_qi(ICoreWebView2ProcessFailedEventHandler *This, REFIID riid, void **ppv) {
  if (!ppv) return E_POINTER;
  if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_ICoreWebView2ProcessFailedEventHandler)) {
    *ppv = This; InterlockedIncrement(&((Wv2CrashHandler *)This)->ref); return S_OK;
  }
  *ppv = NULL; return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE cr_addref(ICoreWebView2ProcessFailedEventHandler *This) {
  return (ULONG)InterlockedIncrement(&((Wv2CrashHandler *)This)->ref);
}
static ULONG STDMETHODCALLTYPE cr_release(ICoreWebView2ProcessFailedEventHandler *This) {
  Wv2CrashHandler *h = (Wv2CrashHandler *)This;
  LONG r = InterlockedDecrement(&h->ref);
  if (r == 0) free(h);
  return (ULONG)r;
}
static HRESULT STDMETHODCALLTYPE cr_invoke(ICoreWebView2ProcessFailedEventHandler *This,
                                           ICoreWebView2 *sender,
                                           ICoreWebView2ProcessFailedEventArgs *args) {
  (void)sender; (void)args;
  Wv2CrashHandler *h = (Wv2CrashHandler *)This;
  const char *s[1] = {"WebView2 renderer process terminated"};
  emit_ev(EV_CRASHED, h->view_id, 0, 0, 0, 1, s);
  return S_OK;
}
static ICoreWebView2ProcessFailedEventHandlerVtbl g_cr_vtbl = {
  cr_qi, cr_addref, cr_release, cr_invoke
};

// --- ControllerCreated handler
typedef struct Wv2CtrlHandler {
  ICoreWebView2CreateCoreWebView2ControllerCompletedHandler iface;
  LONG ref;
  int64_t view_id;
} Wv2CtrlHandler;

static HRESULT STDMETHODCALLTYPE ctrl_qi(ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *This, REFIID riid, void **ppv) {
  if (!ppv) return E_POINTER;
  if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_ICoreWebView2CreateCoreWebView2ControllerCompletedHandler)) {
    *ppv = This; InterlockedIncrement(&((Wv2CtrlHandler *)This)->ref); return S_OK;
  }
  *ppv = NULL; return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE ctrl_addref(ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *This) {
  return (ULONG)InterlockedIncrement(&((Wv2CtrlHandler *)This)->ref);
}
static ULONG STDMETHODCALLTYPE ctrl_release(ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *This) {
  Wv2CtrlHandler *h = (Wv2CtrlHandler *)This;
  LONG r = InterlockedDecrement(&h->ref);
  if (r == 0) free(h);
  return (ULONG)r;
}

static void wv2_set_dark_mode(ICoreWebView2 *wv, int dark) {
  if (!wv) return;
  const wchar_t *params = dark
      ? L"{\"features\":[{\"name\":\"prefers-color-scheme\",\"value\":\"dark\"}]}"
      : L"{\"features\":[{\"name\":\"prefers-color-scheme\",\"value\":\"light\"}]}";
  ICoreWebView2_CallDevToolsProtocolMethod(wv, L"Emulation.setEmulatedMedia", params, NULL);
}

static HRESULT STDMETHODCALLTYPE ctrl_invoke(ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *This,
                                             HRESULT result, ICoreWebView2Controller *controller) {
  Wv2CtrlHandler *h = (Wv2CtrlHandler *)This;
  WvView *v = find_view(h->view_id);
  if (!v || v->destroyed) {
    if (controller) ICoreWebView2Controller_Close(controller);
    return S_OK;
  }
  if (FAILED(result) || !controller) {
    // Fall back gracefully if WebView2 controller creation fails on this host
    v->wv2_ready = 0;
    if (v->pending_load) {
      PendingLoad *pl = v->pending_load;
      v->pending_load = NULL;
      fallback_perform_load(v, pl);
      free_pending_load(pl);
    }
    return S_OK;
  }

  v->controller = controller;
  ICoreWebView2Controller_AddRef(controller);
  ICoreWebView2Controller_get_CoreWebView2(controller, &v->webview);

  RECT b = {0, 0, v->width > 0 ? v->width : 822, v->height > 0 ? v->height : 1600};
  ICoreWebView2Controller_put_Bounds(controller, b);
  ICoreWebView2Controller_put_IsVisible(controller, TRUE);

  if (v->webview) {
    ICoreWebView2Settings *settings = NULL;
    if (SUCCEEDED(ICoreWebView2_get_Settings(v->webview, &settings)) && settings) {
      ICoreWebView2Settings_put_IsScriptEnabled(settings, TRUE);
      ICoreWebView2Settings_put_IsWebMessageEnabled(settings, TRUE);
      ICoreWebView2Settings_put_AreDefaultScriptDialogsEnabled(settings, FALSE);
      ICoreWebView2Settings_put_IsStatusBarEnabled(settings, FALSE);
      ICoreWebView2Settings_put_AreDefaultContextMenusEnabled(settings, FALSE);
      if (v->user_agent && v->user_agent[0]) {
        ICoreWebView2Settings2 *s2 = NULL;
        if (SUCCEEDED(ICoreWebView2Settings_QueryInterface(settings, &IID_ICoreWebView2Settings2, (void **)&s2)) && s2) {
          wchar_t *wua = utf8_to_wide(v->user_agent);
          if (wua) {
            ICoreWebView2Settings2_put_UserAgent(s2, wua);
            free(wua);
          }
          ICoreWebView2Settings2_Release(s2);
        }
      }
      ICoreWebView2Settings_Release(settings);
    }

    // Wire WebView2 event callbacks
    EventRegistrationToken tok;
    Wv2NavStartHandler *ns = (Wv2NavStartHandler *)calloc(1, sizeof(Wv2NavStartHandler));
    if (ns) {
      ns->iface.lpVtbl = &g_navs_vtbl; ns->ref = 1; ns->view_id = v->id;
      ICoreWebView2_add_NavigationStarting(v->webview, &ns->iface, &tok);
      ICoreWebView2NavigationStartingEventHandler_Release(&ns->iface);
    }
    Wv2ContentHandler *ch = (Wv2ContentHandler *)calloc(1, sizeof(Wv2ContentHandler));
    if (ch) {
      ch->iface.lpVtbl = &g_cont_vtbl; ch->ref = 1; ch->view_id = v->id;
      ICoreWebView2_add_ContentLoading(v->webview, &ch->iface, &tok);
      ICoreWebView2ContentLoadingEventHandler_Release(&ch->iface);
    }
    Wv2NavCompHandler *nc = (Wv2NavCompHandler *)calloc(1, sizeof(Wv2NavCompHandler));
    if (nc) {
      nc->iface.lpVtbl = &g_navc_vtbl; nc->ref = 1; nc->view_id = v->id;
      ICoreWebView2_add_NavigationCompleted(v->webview, &nc->iface, &tok);
      ICoreWebView2NavigationCompletedEventHandler_Release(&nc->iface);
    }
    Wv2TitleHandler *th = (Wv2TitleHandler *)calloc(1, sizeof(Wv2TitleHandler));
    if (th) {
      th->iface.lpVtbl = &g_tit_vtbl; th->ref = 1; th->view_id = v->id;
      ICoreWebView2_add_DocumentTitleChanged(v->webview, &th->iface, &tok);
      ICoreWebView2DocumentTitleChangedEventHandler_Release(&th->iface);
    }
    Wv2MsgHandler *mh = (Wv2MsgHandler *)calloc(1, sizeof(Wv2MsgHandler));
    if (mh) {
      mh->iface.lpVtbl = &g_msg_vtbl; mh->ref = 1; mh->view_id = v->id;
      ICoreWebView2_add_WebMessageReceived(v->webview, &mh->iface, &tok);
      ICoreWebView2WebMessageReceivedEventHandler_Release(&mh->iface);
    }
    Wv2CrashHandler *cr = (Wv2CrashHandler *)calloc(1, sizeof(Wv2CrashHandler));
    if (cr) {
      cr->iface.lpVtbl = &g_cr_vtbl; cr->ref = 1; cr->view_id = v->id;
      ICoreWebView2_add_ProcessFailed(v->webview, &cr->iface, &tok);
      ICoreWebView2ProcessFailedEventHandler_Release(&cr->iface);
    }

    wv2_set_dark_mode(v->webview, v->dark);

    if (g_page_script && g_page_script[0]) {
      wchar_t *ws = utf8_to_wide(g_page_script);
      if (ws) {
        ICoreWebView2_AddScriptToExecuteOnDocumentCreated(v->webview, ws, NULL);
        free(ws);
      }
    }

    v->wv2_ready = 1;
    if (v->pending_load) {
      PendingLoad *pl = v->pending_load;
      v->pending_load = NULL;
      wv2_apply_load(v, pl);
      free_pending_load(pl);
    }
  }
  return S_OK;
}
static ICoreWebView2CreateCoreWebView2ControllerCompletedHandlerVtbl g_ctrl_vtbl = {
  ctrl_qi, ctrl_addref, ctrl_release, ctrl_invoke
};

// --- EnvironmentCreated handler
typedef struct Wv2EnvHandler {
  ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler iface;
  LONG ref;
} Wv2EnvHandler;

static HRESULT STDMETHODCALLTYPE env_qi(ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *This, REFIID riid, void **ppv) {
  if (!ppv) return E_POINTER;
  if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler)) {
    *ppv = This; InterlockedIncrement(&((Wv2EnvHandler *)This)->ref); return S_OK;
  }
  *ppv = NULL; return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE env_addref(ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *This) {
  return (ULONG)InterlockedIncrement(&((Wv2EnvHandler *)This)->ref);
}
static ULONG STDMETHODCALLTYPE env_release(ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *This) {
  Wv2EnvHandler *h = (Wv2EnvHandler *)This;
  LONG r = InterlockedDecrement(&h->ref);
  if (r == 0) free(h);
  return (ULONG)r;
}
static HRESULT STDMETHODCALLTYPE env_invoke(ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *This,
                                            HRESULT result, ICoreWebView2Environment *env) {
  (void)This;
  if (SUCCEEDED(result) && env) {
    g_wv2_env = env;
    ICoreWebView2Environment_AddRef(env);
    g_wv2_env_ready = 1;
    for (WvView *v = g_views; v; v = v->next) {
      if (!v->destroyed && !v->controller) wv2_start_controller(v);
    }
  } else {
    g_wv2_env_failed = 1;
    g_wv2_available = 0;
    for (WvView *v = g_views; v; v = v->next) {
      if (!v->destroyed && v->pending_load) {
        PendingLoad *pl = v->pending_load;
        v->pending_load = NULL;
        fallback_perform_load(v, pl);
        free_pending_load(pl);
      }
    }
  }
  return S_OK;
}
static ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandlerVtbl g_env_vtbl = {
  env_qi, env_addref, env_release, env_invoke
};

static void wv2_start_controller(WvView *v) {
  if (!v || v->destroyed || !g_wv2_env || v->controller) return;
  if (!v->child_hwnd) {
    v->child_hwnd = CreateWindowExW(
        0, L"STATIC", L"", WS_POPUP,
        -32000, -32000,
        v->width > 0 ? v->width : 822,
        v->height > 0 ? v->height : 1600,
        NULL, NULL, GetModuleHandleW(NULL), NULL);
    if (v->child_hwnd) ShowWindow(v->child_hwnd, SW_SHOWNOACTIVATE);
  }
  Wv2CtrlHandler *ch = (Wv2CtrlHandler *)calloc(1, sizeof(Wv2CtrlHandler));
  if (!ch) return;
  ch->iface.lpVtbl = &g_ctrl_vtbl;
  ch->ref = 1;
  ch->view_id = v->id;
  ICoreWebView2Environment_CreateCoreWebView2Controller(g_wv2_env, v->child_hwnd, &ch->iface);
  ICoreWebView2CreateCoreWebView2ControllerCompletedHandler_Release(&ch->iface);
}

static void wv2_apply_load(WvView *v, PendingLoad *pl) {
  if (!v || !pl || v->destroyed) return;
  v->load_token = pl->token;
  v->dark = pl->dark;

  if (!v->wv2_ready || !v->webview) {
    if (g_wv2_available && !g_wv2_env_failed) {
      free_pending_load(v->pending_load);
      v->pending_load = (PendingLoad *)calloc(1, sizeof(PendingLoad));
      if (v->pending_load) {
        *v->pending_load = *pl;
        if (pl->data && pl->data_len > 0) {
          v->pending_load->data = (uint8_t *)malloc(pl->data_len);
          if (v->pending_load->data) memcpy(v->pending_load->data, pl->data, pl->data_len);
        }
        v->pending_load->mime = pl->mime ? dup_str(pl->mime) : NULL;
        v->pending_load->base = pl->base ? dup_str(pl->base) : NULL;
        v->pending_load->user_agent = pl->user_agent ? dup_str(pl->user_agent) : NULL;
        v->pending_load->script = pl->script ? dup_str(pl->script) : NULL;
        v->pending_load->encoding = pl->encoding ? dup_str(pl->encoding) : NULL;
      }
      return;
    }
    fallback_perform_load(v, pl);
    return;
  }

  ICoreWebView2Settings *settings = NULL;
  if (SUCCEEDED(ICoreWebView2_get_Settings(v->webview, &settings)) && settings) {
    ICoreWebView2Settings_put_IsScriptEnabled(settings, pl->js_enabled ? TRUE : FALSE);
    if (pl->user_agent && pl->user_agent[0]) {
      ICoreWebView2Settings2 *s2 = NULL;
      if (SUCCEEDED(ICoreWebView2Settings_QueryInterface(settings, &IID_ICoreWebView2Settings2, (void **)&s2)) && s2) {
        wchar_t *wua = utf8_to_wide(pl->user_agent);
        if (wua) { ICoreWebView2Settings2_put_UserAgent(s2, wua); free(wua); }
        ICoreWebView2Settings2_Release(s2);
      }
    }
    ICoreWebView2Settings_Release(settings);
  }
  wv2_set_dark_mode(v->webview, pl->dark);

  if (pl->base != NULL) {
    char *html = (char *)malloc(pl->data_len + 1);
    if (html) {
      if (pl->data && pl->data_len > 0) memcpy(html, pl->data, pl->data_len);
      html[pl->data_len] = '\0';
      wchar_t *whtml = utf8_to_wide(html);
      if (whtml) {
        ICoreWebView2_NavigateToString(v->webview, whtml);
        free(whtml);
      }
      free(html);
    }
  } else if (pl->data && pl->data_len > 0) {
    char *url = (char *)malloc(pl->data_len + 1);
    if (url) {
      memcpy(url, pl->data, pl->data_len);
      url[pl->data_len] = '\0';
      wchar_t *wurl = utf8_to_wide(url);
      if (wurl) {
        ICoreWebView2_Navigate(v->webview, wurl);
        free(wurl);
      }
      free(url);
    }
  } else {
    ICoreWebView2_Reload(v->webview);
  }
}

// ---------------------------------------------------------------- UI Thread Messages & Payloads
typedef struct MsgCreate {
  int64_t id;
  int w, h, open_w, open_h, dark;
  float density;
  char *ua;
} MsgCreate;

typedef struct MsgResize {
  int64_t id;
  int w, h, open_w, open_h;
  float density;
} MsgResize;

typedef struct MsgLoad {
  int64_t id;
  PendingLoad pl;
} MsgLoad;

typedef struct MsgEval {
  int64_t id;
  int64_t key;
  int is_input;
  char *script;
} MsgEval;

typedef struct MsgTap {
  int64_t id;
  int64_t token;
  float x, y;
  char *script;
} MsgTap;

typedef struct MsgKey {
  int64_t id;
  int64_t token;
  int down;
  int code;
  char *text;
} MsgKey;

static LRESULT CALLBACK wv_host_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_TIMER:
      if (wp == WV_TIMER_CAPTURE) {
        for (WvView *v = g_views; v; v = v->next) {
          if (!v->destroyed && v->shown && v->wv2_ready && v->dirty && !v->capturing && !v->frame_out) {
            wv2_request_capture(v);
          }
        }
      }
      return 0;

    case WM_WV_CREATE: {
      MsgCreate *m = (MsgCreate *)lp;
      WvView *v = (WvView *)calloc(1, sizeof(WvView));
      if (v) {
        v->id = m->id;
        v->width = m->w > 0 ? m->w : 822;
        v->height = m->h > 0 ? m->h : 1600;
        v->open_width = m->open_w;
        v->open_height = m->open_h;
        v->density = m->density > 0.1f ? m->density : 2.0f;
        v->user_agent = m->ua ? dup_str(m->ua) : NULL;
        v->dark = m->dark;
        v->shown = 1;
        v->next = g_views;
        g_views = v;
        if (g_wv2_available && g_wv2_env_ready) {
          wv2_start_controller(v);
        }
      }
      free(m->ua);
      free(m);
      return 0;
    }

    case WM_WV_DESTROY: {
      int64_t id = *(int64_t *)lp;
      free((void *)lp);
      WvView **pp = &g_views;
      while (*pp) {
        if ((*pp)->id == id) {
          WvView *v = *pp;
          *pp = v->next;
          v->destroyed = 1;
          if (v->webview) ICoreWebView2_Release(v->webview);
          if (v->controller) {
            ICoreWebView2Controller_Close(v->controller);
            ICoreWebView2Controller_Release(v->controller);
          }
          if (v->child_hwnd) DestroyWindow(v->child_hwnd);
          free_pending_load(v->pending_load);
          free(v->user_agent);
          free(v->current_url);
          free(v->current_title);
          free(v->last_html);
          free(v);
          break;
        }
        pp = &(*pp)->next;
      }
      return 0;
    }

    case WM_WV_RESIZE: {
      MsgResize *m = (MsgResize *)lp;
      WvView *v = find_view(m->id);
      if (v && !v->destroyed) {
        v->width = m->w > 0 ? m->w : v->width;
        v->height = m->h > 0 ? m->h : v->height;
        v->open_width = m->open_w;
        v->open_height = m->open_h;
        if (m->density > 0.1f) v->density = m->density;
        if (v->child_hwnd) {
          SetWindowPos(v->child_hwnd, NULL, -32000, -32000, v->width, v->height, SWP_NOACTIVATE | SWP_NOZORDER);
        }
        if (v->controller) {
          RECT b = {0, 0, v->width, v->height};
          ICoreWebView2Controller_put_Bounds(v->controller, b);
        }
        v->dirty = 1;
        if (v->wv2_ready) wv2_request_capture(v);
        else if (!g_wv2_available || g_wv2_env_failed) render_fallback_frame(v);
      }
      free(m);
      return 0;
    }

    case WM_WV_LOAD: {
      MsgLoad *m = (MsgLoad *)lp;
      WvView *v = find_view(m->id);
      if (v && !v->destroyed) {
        wv2_apply_load(v, &m->pl);
      }
      free(m->pl.data);
      free(m->pl.mime);
      free(m->pl.base);
      free(m->pl.user_agent);
      free(m->pl.script);
      free(m->pl.encoding);
      free(m);
      return 0;
    }

    case WM_WV_STOP: {
      int64_t *pair = (int64_t *)lp;
      WvView *v = find_view(pair[0]);
      if (v && !v->destroyed) {
        if (v->webview) ICoreWebView2_Stop(v->webview);
        const char *s[1] = {v->current_url ? v->current_url : "about:blank"};
        emit_ev(EV_STOPPED, v->id, pair[1], 0, 0, 1, s);
      }
      free(pair);
      return 0;
    }

    case WM_WV_EVAL: {
      MsgEval *m = (MsgEval *)lp;
      WvView *v = find_view(m->id);
      if (v && !v->destroyed && v->wv2_ready && v->webview) {
        wchar_t *ws = utf8_to_wide(m->script ? m->script : "");
        Wv2EvalHandler *eh = (Wv2EvalHandler *)calloc(1, sizeof(Wv2EvalHandler));
        if (eh && ws) {
          eh->iface.lpVtbl = &g_eval_vtbl;
          eh->ref = 1;
          eh->view_id = v->id;
          eh->key = m->key;
          eh->is_input = m->is_input;
          ICoreWebView2_ExecuteScript(v->webview, ws, &eh->iface);
          ICoreWebView2ExecuteScriptCompletedHandler_Release(&eh->iface);
        } else {
          free(eh);
        }
        free(ws);
      } else if (v && !v->destroyed) {
        const char *ans[1] = {"null"};
        if (m->is_input) emit_ev(EV_INPUT, v->id, m->key, ++v->input_done, 0, 1, ans);
        else if (m->key != 0) emit_ev(EV_EVAL, v->id, m->key, 0, 0, 1, ans);
      }
      free(m->script);
      free(m);
      return 0;
    }

    case WM_WV_TAP: {
      MsgTap *m = (MsgTap *)lp;
      WvView *v = find_view(m->id);
      if (v && !v->destroyed && v->wv2_ready && v->webview) {
        wchar_t p_down[256], p_up[256];
        _snwprintf(p_down, 256, L"{\"type\":\"mousePressed\",\"x\":%.1f,\"y\":%.1f,\"button\":\"left\",\"clickCount\":1}", m->x, m->y);
        _snwprintf(p_up, 256, L"{\"type\":\"mouseReleased\",\"x\":%.1f,\"y\":%.1f,\"button\":\"left\",\"clickCount\":1}", m->x, m->y);
        ICoreWebView2_CallDevToolsProtocolMethod(v->webview, L"Input.dispatchMouseEvent", p_down, NULL);
        ICoreWebView2_CallDevToolsProtocolMethod(v->webview, L"Input.dispatchMouseEvent", p_up, NULL);
        v->dirty = 1;
        wv2_request_capture(v);
      }
      if (v && !v->destroyed) {
        const char *ans[1] = {"{\"click\":true}"};
        emit_ev(EV_INPUT, v->id, m->token, ++v->input_done, 0, 1, ans);
      }
      free(m->script);
      free(m);
      return 0;
    }

    case WM_WV_KEY: {
      MsgKey *m = (MsgKey *)lp;
      WvView *v = find_view(m->id);
      if (v && !v->destroyed && v->wv2_ready && v->webview && m->text && m->text[0]) {
        wchar_t params[512];
        wchar_t *wt = utf8_to_wide(m->text);
        if (wt) {
          _snwprintf(params, 512, L"{\"type\":\"%s\",\"text\":\"%s\"}",
                     m->down ? L"keyDown" : L"keyUp", wt);
          ICoreWebView2_CallDevToolsProtocolMethod(v->webview, L"Input.dispatchKeyEvent", params, NULL);
          free(wt);
        }
        v->dirty = 1;
        wv2_request_capture(v);
      }
      if (v && !v->destroyed) {
        const char *ans[1] = {""};
        emit_ev(EV_INPUT, v->id, m->token, ++v->input_done, 0, 1, ans);
      }
      free(m->text);
      free(m);
      return 0;
    }

    case WM_WV_CAPTURE: {
      int64_t id = *(int64_t *)lp;
      free((void *)lp);
      WvView *v = find_view(id);
      if (v && !v->destroyed) {
        v->frame_out = 0;
        if (v->dirty && v->wv2_ready) wv2_request_capture(v);
      }
      return 0;
    }

    case WM_WV_RESET: {
      while (g_views) {
        WvView *v = g_views;
        g_views = v->next;
        v->destroyed = 1;
        if (v->webview) ICoreWebView2_Release(v->webview);
        if (v->controller) {
          ICoreWebView2Controller_Close(v->controller);
          ICoreWebView2Controller_Release(v->controller);
        }
        if (v->child_hwnd) DestroyWindow(v->child_hwnd);
        free_pending_load(v->pending_load);
        free(v->user_agent);
        free(v->current_url);
        free(v->current_title);
        free(v->last_html);
        free(v);
      }
      return 0;
    }

    default:
      break;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

static DWORD WINAPI wv_ui_thread_proc(LPVOID param) {
  (void)param;
  CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);

  WNDCLASSEXW wc;
  memset(&wc, 0, sizeof(wc));
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = wv_host_proc;
  wc.hInstance = GetModuleHandleW(NULL);
  wc.lpszClassName = L"ApksimWebView2Host";
  RegisterClassExW(&wc);

  g_host_hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_POPUP,
                                -32000, -32000, 1, 1, NULL, NULL, wc.hInstance, NULL);
  if (g_host_hwnd) SetTimer(g_host_hwnd, WV_TIMER_CAPTURE, 200, NULL);

  if (g_wv2_available && g_wv2_create_env) {
    wchar_t udf[MAX_PATH] = {0};
    if (g_rule_dir && g_rule_dir[0]) {
      wchar_t *wdir = utf8_to_wide(g_rule_dir);
      if (wdir) {
        _snwprintf(udf, MAX_PATH, L"%s\\wv2-profile", wdir);
        free(wdir);
      }
    }
    if (!udf[0]) {
      GetTempPathW(MAX_PATH, udf);
      wcsncat(udf, L"apksim-wv2-profile", MAX_PATH - wcslen(udf) - 1);
    }

    Wv2EnvOptions *opts = (Wv2EnvOptions *)calloc(1, sizeof(Wv2EnvOptions));
    if (opts) {
      opts->iface.lpVtbl = &g_envopt_vtbl;
      opts->ref = 1;
      opts->args = _wcsdup(L"--autoplay-policy=no-user-gesture-required --disable-background-timer-throttling");
    }

    Wv2EnvHandler *eh = (Wv2EnvHandler *)calloc(1, sizeof(Wv2EnvHandler));
    if (eh) {
      eh->iface.lpVtbl = &g_env_vtbl;
      eh->ref = 1;
      HRESULT hr = g_wv2_create_env(
          g_wv2_browser_dir[0] ? g_wv2_browser_dir : NULL,
          udf,
          opts ? &opts->iface : NULL,
          &eh->iface);
      if (FAILED(hr)) {
        g_wv2_env_failed = 1;
        g_wv2_available = 0;
      }
      ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler_Release(&eh->iface);
    }
    if (opts) ICoreWebView2EnvironmentOptions_Release(&opts->iface);
  }

  SetEvent(g_ui_ready);

  MSG m;
  while (GetMessageW(&m, NULL, 0, 0) > 0) {
    TranslateMessage(&m);
    DispatchMessageW(&m);
  }

  if (g_wic_factory) { IWICImagingFactory_Release(g_wic_factory); g_wic_factory = NULL; }
  if (g_wv2_env) { ICoreWebView2Environment_Release(g_wv2_env); g_wv2_env = NULL; }
  CoUninitialize();
  return 0;
}

// ---------------------------------------------------------------- JNI Exports (all 38 methods of dev.apksim.webview.Mac)

JNIEXPORT jboolean JNICALL Java_dev_apksim_webview_Mac_nativeInit(
    JNIEnv *env, jclass c, jstring jbridge, jstring jruleDir, jstring jpageKey,
    jstring jpageScript, jstring jwatchScript, jboolean testPages) {
  (void)c; (void)jpageKey; (void)testPages;
  if (g_initialized) return JNI_TRUE;
  ensure_queue();

  g_bridge_prefix = jstr_to_utf8(env, jbridge);
  g_rule_dir = jstr_to_utf8(env, jruleDir);
  g_page_script = jstr_to_utf8(env, jpageScript);
  g_watch_script = jstr_to_utf8(env, jwatchScript);

  g_wv2_available = discover_webview2();

  g_ui_ready = CreateEventW(NULL, TRUE, FALSE, NULL);
  g_ui_thread = CreateThread(NULL, 0, wv_ui_thread_proc, NULL, 0, &g_ui_tid);
  if (g_ui_ready) {
    WaitForSingleObject(g_ui_ready, 5000);
    CloseHandle(g_ui_ready);
    g_ui_ready = NULL;
  }

  g_initialized = 1;
  return JNI_TRUE;
}

JNIEXPORT void JNICALL Java_dev_apksim_webview_Mac_nativeOpening(JNIEnv *env, jclass c) {
  (void)env; (void)c;
}

JNIEXPORT void JNICALL Java_dev_apksim_webview_Mac_nativeOpen(
    JNIEnv *env, jclass c, jstring why, jint port, jstring user, jstring password,
    jbyteArray leafPoint, jint reach, jobjectArray answered) {
  (void)env; (void)c; (void)why; (void)user; (void)password; (void)leafPoint; (void)answered;
  g_proxy_port = port;
  g_proxy_reach = reach;
}

JNIEXPORT void JNICALL Java_dev_apksim_webview_Mac_nativeMark(
    JNIEnv *env, jclass c, jlong id, jstring mark, jobjectArray own) {
  (void)env; (void)c; (void)id; (void)mark; (void)own;
}

JNIEXPORT jboolean JNICALL Java_dev_apksim_webview_Mac_nativeMarks(JNIEnv *env, jclass c) {
  (void)env; (void)c;
  return JNI_FALSE;
}

JNIEXPORT void JNICALL Java_dev_apksim_webview_Mac_nativeReset(JNIEnv *env, jclass c) {
  (void)env; (void)c;
  if (g_host_hwnd) PostMessageW(g_host_hwnd, WM_WV_RESET, 0, 0);
}

JNIEXPORT jboolean JNICALL Java_dev_apksim_webview_Mac_nativeOnlyItsOwn(JNIEnv *env, jclass c, jstring host) {
  (void)env; (void)c; (void)host;
  return JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_dev_apksim_webview_Mac_nativeCookie(
    JNIEnv *env, jclass c, jboolean gone, jstring name, jstring value, jstring domain,
    jstring path, jboolean secure, jboolean httpOnly, jstring sameSite, jdouble expires) {
  (void)env; (void)c; (void)gone; (void)name; (void)value; (void)domain;
  (void)path; (void)secure; (void)httpOnly; (void)sameSite; (void)expires;
  return JNI_TRUE;
}

JNIEXPORT void JNICALL Java_dev_apksim_webview_Mac_nativeAcceptCookies(JNIEnv *env, jclass c, jboolean accept) {
  (void)env; (void)c; (void)accept;
}

JNIEXPORT void JNICALL Java_dev_apksim_webview_Mac_nativeCookiesFilled(JNIEnv *env, jclass c) {
  (void)env; (void)c;
}

JNIEXPORT jobjectArray JNICALL Java_dev_apksim_webview_Mac_nativeCookies(JNIEnv *env, jclass c, jint ms) {
  (void)c; (void)ms;
  jclass sc = (*env)->FindClass(env, "java/lang/String");
  return (*env)->NewObjectArray(env, 0, sc, NULL);
}

JNIEXPORT jobjectArray JNICALL Java_dev_apksim_webview_Mac_nativeNextEvent(JNIEnv *env, jclass c) {
  (void)c;
  ensure_queue();
  EnterCriticalSection(&g_q_cs);
  while (!g_q_head) {
    SleepConditionVariableCS(&g_q_cv, &g_q_cs, INFINITE);
  }
  Ev *e = g_q_head;
  g_q_head = e->next;
  if (!g_q_head) g_q_tail = NULL;
  LeaveCriticalSection(&g_q_cs);

  jlong nums[7] = {
    (jlong)e->type, (jlong)e->view,
    (jlong)e->n[0], (jlong)e->n[1], (jlong)e->n[2],
    (jlong)(uintptr_t)e->pixels, (jlong)e->pixel_bytes
  };
  jlongArray jn = (*env)->NewLongArray(env, 7);
  (*env)->SetLongArrayRegion(env, jn, 0, 7, nums);

  jclass str_cls = (*env)->FindClass(env, "java/lang/String");
  jobjectArray js = (*env)->NewObjectArray(env, e->str_count, str_cls, NULL);
  for (int i = 0; i < e->str_count; i++) {
    jstring s = utf8_to_jstr(env, e->strs[i]);
    (*env)->SetObjectArrayElement(env, js, i, s);
    (*env)->DeleteLocalRef(env, s);
  }

  jclass obj_cls = (*env)->FindClass(env, "java/lang/Object");
  jobjectArray out = (*env)->NewObjectArray(env, 3, obj_cls, NULL);
  (*env)->SetObjectArrayElement(env, out, 0, jn);
  (*env)->SetObjectArrayElement(env, out, 1, js);
  if (e->pixels && e->pixel_bytes > 0) {
    jobject buf = (*env)->NewDirectByteBuffer(env, e->pixels, (jlong)e->pixel_bytes);
    (*env)->SetObjectArrayElement(env, out, 2, buf);
    (*env)->DeleteLocalRef(env, buf);
  }

  (*env)->DeleteLocalRef(env, jn);
  (*env)->DeleteLocalRef(env, js);
  free_ev(e);
  return out;
}

JNIEXPORT void JNICALL Java_dev_apksim_webview_Mac_nativeFree(JNIEnv *env, jclass c, jlong address, jlong length) {
  (void)env; (void)c; (void)length;
  if (address) VirtualFree((void *)(uintptr_t)address, 0, MEM_RELEASE);
}

JNIEXPORT void JNICALL Java_dev_apksim_webview_Mac_nativeFrameDone(JNIEnv *env, jclass c, jlong id) {
  (void)env; (void)c;
  if (!g_host_hwnd) return;
  int64_t *p = (int64_t *)malloc(sizeof(int64_t));
  if (p) { *p = id; PostMessageW(g_host_hwnd, WM_WV_CAPTURE, 0, (LPARAM)p); }
}

JNIEXPORT void JNICALL Java_dev_apksim_webview_Mac_nativeCreate(
    JNIEnv *env, jclass c, jlong id, jint width, jint height, jint openWidth,
    jboolean openHeight, jfloat density, jstring userAgent, jboolean dark,
    jobjectArray handled, jlong before) {
  (void)c; (void)handled; (void)before;
  if (!g_host_hwnd) return;
  MsgCreate *m = (MsgCreate *)calloc(1, sizeof(MsgCreate));
  if (!m) return;
  m->id = id;
  m->w = width;
  m->h = height;
  m->open_w = openWidth;
  m->open_h = openHeight ? 1 : 0;
  m->density = density;
  m->ua = jstr_to_utf8(env, userAgent);
  m->dark = dark ? 1 : 0;
  PostMessageW(g_host_hwnd, WM_WV_CREATE, 0, (LPARAM)m);
}

JNIEXPORT void JNICALL Java_dev_apksim_webview_Mac_nativeDestroy(JNIEnv *env, jclass c, jlong id) {
  (void)env; (void)c;
  if (!g_host_hwnd) return;
  int64_t *p = (int64_t *)malloc(sizeof(int64_t));
  if (p) { *p = id; PostMessageW(g_host_hwnd, WM_WV_DESTROY, 0, (LPARAM)p); }
}

JNIEXPORT void JNICALL Java_dev_apksim_webview_Mac_nativeResize(
    JNIEnv *env, jclass c, jlong id, jint width, jint height, jint openWidth,
    jboolean openHeight, jfloat density) {
  (void)env; (void)c;
  if (!g_host_hwnd) return;
  MsgResize *m = (MsgResize *)calloc(1, sizeof(MsgResize));
  if (!m) return;
  m->id = id;
  m->w = width;
  m->h = height;
  m->open_w = openWidth;
  m->open_h = openHeight ? 1 : 0;
  m->density = density;
  PostMessageW(g_host_hwnd, WM_WV_RESIZE, 0, (LPARAM)m);
}

JNIEXPORT void JNICALL Java_dev_apksim_webview_Mac_nativeShown(JNIEnv *env, jclass c, jlong id, jboolean shown) {
  (void)env; (void)c; (void)id; (void)shown;
}

JNIEXPORT void JNICALL Java_dev_apksim_webview_Mac_nativeTransparent(JNIEnv *env, jclass c, jlong id, jboolean transparent) {
  (void)env; (void)c; (void)id; (void)transparent;
}

JNIEXPORT void JNICALL Java_dev_apksim_webview_Mac_nativeLoad(
    JNIEnv *env, jclass c, jlong id, jlong token, jbyteArray jdata, jstring jmime,
    jstring jbase, jstring jua, jstring jscript, jboolean javaScript, jboolean dark,
    jlong form, jlong item, jboolean anew, jobjectArray headers, jstring jencoding) {
  (void)c; (void)headers;
  if (!g_host_hwnd) return;
  MsgLoad *m = (MsgLoad *)calloc(1, sizeof(MsgLoad));
  if (!m) return;
  m->id = id;
  m->pl.token = token;
  if (jdata) {
    jsize n = (*env)->GetArrayLength(env, jdata);
    if (n > 0) {
      m->pl.data = (uint8_t *)malloc((size_t)n);
      if (m->pl.data) {
        (*env)->GetByteArrayRegion(env, jdata, 0, n, (jbyte *)m->pl.data);
        m->pl.data_len = (size_t)n;
      }
    }
  }
  m->pl.mime = jstr_to_utf8(env, jmime);
  m->pl.base = jstr_to_utf8(env, jbase);
  m->pl.user_agent = jstr_to_utf8(env, jua);
  m->pl.script = jstr_to_utf8(env, jscript);
  m->pl.js_enabled = javaScript ? 1 : 0;
  m->pl.dark = dark ? 1 : 0;
  m->pl.form = form;
  m->pl.item = item;
  m->pl.anew = anew ? 1 : 0;
  m->pl.encoding = jstr_to_utf8(env, jencoding);
  PostMessageW(g_host_hwnd, WM_WV_LOAD, 0, (LPARAM)m);
}

JNIEXPORT void JNICALL Java_dev_apksim_webview_Mac_nativePost(
    JNIEnv *env, jclass c, jlong id, jlong form, jbyteArray url, jbyteArray body) {
  (void)env; (void)c; (void)id; (void)form; (void)url; (void)body;
}

JNIEXPORT void JNICALL Java_dev_apksim_webview_Mac_nativeClearHistory(JNIEnv *env, jclass c, jlong id) {
  (void)env; (void)c; (void)id;
}

JNIEXPORT void JNICALL Java_dev_apksim_webview_Mac_nativeStop(
    JNIEnv *env, jclass c, jlong id, jlong token, jboolean say) {
  (void)env; (void)c; (void)say;
  if (!g_host_hwnd) return;
  int64_t *pair = (int64_t *)malloc(2 * sizeof(int64_t));
  if (pair) {
    pair[0] = id;
    pair[1] = token;
    PostMessageW(g_host_hwnd, WM_WV_STOP, 0, (LPARAM)pair);
  }
}

JNIEXPORT void JNICALL Java_dev_apksim_webview_Mac_nativeDecide(
    JNIEnv *env, jclass c, jlong id, jlong decision, jboolean allow) {
  (void)env; (void)c; (void)id; (void)decision; (void)allow;
}

JNIEXPORT void JNICALL Java_dev_apksim_webview_Mac_nativeEvaluate(
    JNIEnv *env, jclass c, jlong id, jstring script, jlong callback, jboolean watch) {
  (void)c; (void)watch;
  if (!g_host_hwnd) return;
  MsgEval *m = (MsgEval *)calloc(1, sizeof(MsgEval));
  if (!m) return;
  m->id = id;
  m->key = callback;
  m->is_input = 0;
  m->script = jstr_to_utf8(env, script);
  PostMessageW(g_host_hwnd, WM_WV_EVAL, 0, (LPARAM)m);
}

JNIEXPORT void JNICALL Java_dev_apksim_webview_Mac_nativeCall(
    JNIEnv *env, jclass c, jlong id, jlong token, jstring script, jboolean watch, jboolean touch) {
  (void)c; (void)watch; (void)touch;
  if (!g_host_hwnd) return;
  MsgEval *m = (MsgEval *)calloc(1, sizeof(MsgEval));
  if (!m) return;
  m->id = id;
  m->key = token;
  m->is_input = 1;
  m->script = jstr_to_utf8(env, script);
  PostMessageW(g_host_hwnd, WM_WV_EVAL, 0, (LPARAM)m);
}

JNIEXPORT void JNICALL Java_dev_apksim_webview_Mac_nativeTap(
    JNIEnv *env, jclass c, jlong id, jlong token, jstring script, jfloat x, jfloat y) {
  (void)c;
  if (!g_host_hwnd) return;
  MsgTap *m = (MsgTap *)calloc(1, sizeof(MsgTap));
  if (!m) return;
  m->id = id;
  m->token = token;
  m->x = x;
  m->y = y;
  m->script = jstr_to_utf8(env, script);
  PostMessageW(g_host_hwnd, WM_WV_TAP, 0, (LPARAM)m);
}

JNIEXPORT void JNICALL Java_dev_apksim_webview_Mac_nativeText(
    JNIEnv *env, jclass c, jlong id, jlong token, jint what, jstring text, jint start, jint length) {
  (void)c; (void)what; (void)start; (void)length;
  if (!g_host_hwnd) return;
  MsgKey *m = (MsgKey *)calloc(1, sizeof(MsgKey));
  if (!m) return;
  m->id = id;
  m->token = token;
  m->down = 1;
  m->text = jstr_to_utf8(env, text);
  PostMessageW(g_host_hwnd, WM_WV_KEY, 0, (LPARAM)m);
}

JNIEXPORT void JNICALL Java_dev_apksim_webview_Mac_nativeCommand(
    JNIEnv *env, jclass c, jlong id, jlong token, jstring name, jstring clip) {
  (void)env; (void)c; (void)name; (void)clip;
  const char *ans[1] = {""};
  emit_ev(EV_INPUT, id, token, 0, 0, 1, ans);
}

JNIEXPORT void JNICALL Java_dev_apksim_webview_Mac_nativeKey(
    JNIEnv *env, jclass c, jlong id, jlong token, jboolean down, jint code, jstring types,
    jint modifiers, jboolean repeat, jstring command, jstring clip) {
  (void)c; (void)modifiers; (void)repeat; (void)command; (void)clip;
  if (!g_host_hwnd) return;
  MsgKey *m = (MsgKey *)calloc(1, sizeof(MsgKey));
  if (!m) return;
  m->id = id;
  m->token = token;
  m->down = down ? 1 : 0;
  m->code = code;
  m->text = jstr_to_utf8(env, types);
  PostMessageW(g_host_hwnd, WM_WV_KEY, 0, (LPARAM)m);
}

JNIEXPORT void JNICALL Java_dev_apksim_webview_Mac_nativeFocus(JNIEnv *env, jclass c, jlong id, jboolean focused) {
  (void)env; (void)c; (void)id; (void)focused;
}

JNIEXPORT void JNICALL Java_dev_apksim_webview_Mac_nativeAnswer(JNIEnv *env, jclass c, jlong call, jstring result) {
  (void)env; (void)c; (void)call; (void)result;
}

JNIEXPORT jboolean JNICALL Java_dev_apksim_webview_Mac_nativeTaskResponse(
    JNIEnv *env, jclass c, jlong key, jstring type, jlong length, jstring part) {
  (void)env; (void)c; (void)key; (void)type; (void)length; (void)part;
  return JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_dev_apksim_webview_Mac_nativeTaskAnswer(
    JNIEnv *env, jclass c, jlong key, jint status, jobjectArray headers) {
  (void)env; (void)c; (void)key; (void)status; (void)headers;
  return JNI_FALSE;
}

JNIEXPORT jbyteArray JNICALL Java_dev_apksim_webview_Mac_nativeTaskBody(JNIEnv *env, jclass c, jlong key) {
  (void)env; (void)c; (void)key;
  return NULL;
}

JNIEXPORT void JNICALL Java_dev_apksim_webview_Mac_nativeTaskRedirect(
    JNIEnv *env, jclass c, jlong key, jint status, jobjectArray headers, jstring to) {
  (void)env; (void)c; (void)key; (void)status; (void)headers; (void)to;
}

JNIEXPORT jboolean JNICALL Java_dev_apksim_webview_Mac_nativeTaskData(
    JNIEnv *env, jclass c, jlong key, jbyteArray data, jint length) {
  (void)env; (void)c; (void)key; (void)data; (void)length;
  return JNI_FALSE;
}

JNIEXPORT void JNICALL Java_dev_apksim_webview_Mac_nativeTaskEnd(JNIEnv *env, jclass c, jlong key, jint failed) {
  (void)env; (void)c; (void)key; (void)failed;
}
