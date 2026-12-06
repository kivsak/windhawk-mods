// ==WindhawkMod==
// @id              hide-desktop-icon-text
// @name            Hide Desktop Icon Text and Shortcut Arrows
// @description     Provides options to hide icon text labels (keeping folder names) and remove shortcut arrow overlays on the desktop.
// @version         1.6.0
// @author          kivsak
// @github          https://github.com/kivsak
// @include         explorer.exe
// @architecture    x86-64
// @compilerOptions -lole32 -lshlwapi -lgdi32 -lcomctl32
// ==/WindhawkMod==

// ==WindhawkModReadme==
/*
Provides options to hide desktop icon labels (keeping folder names) and remove the shortcut arrow overlay.

### Features
* **Hide Icon Text**: Hides text labels for files and shortcuts on the desktop while preserving folder names.
* **Hide Shortcut Arrows**: Removes the standard shortcut arrow overlay live without requiring registry edits or administrator rights.

### Notes
* The shortcut arrow removal affects the entire running Explorer session (desktop and File Explorer windows).
* Turning the arrow option off, or disabling the mod, brings the arrows back right away.

### Changes in 1.6.0
* The arrow is blanked in its own slot of the shell's icon lists. 1.5.0 added a
  blank image in a new slot at the end instead; Windows refills those slots when
  it refreshes its icon cache, so other icons (such as Photos) showed up in the
  corner of shortcuts.
* Any image list asked to draw the shortcut overlay skips it, so the arrow stays
  hidden at custom desktop icon sizes and after icon cache, theme or DPI changes.
* The arrow is hidden again when the desktop is recreated or display settings change.
* Loading the mod no longer sends a file association change notification.

### Known limitation
Folder detection matches the drawn text against actual desktop folder names. If a *file* has
exactly the same name as a *folder* on the desktop, that file's label will also be kept.
*/
// ==/WindhawkModReadme==

// ==WindhawkModSettings==
/*
- hide_text: true
  $name: Hide desktop icon text
  $description: Hides text labels for files and shortcuts on the desktop (keeps folder names).
- hide_arrows: true
  $name: Remove shortcut arrows
  $description: Removes the shortcut arrow overlay from icons (applies to the whole Explorer session).
*/
// ==/WindhawkModSettings==

#include <windhawk_utils.h>

#include <windows.h>
#include <commctrl.h>
#include <commoncontrols.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <objbase.h>

#include <algorithm>
#include <cstddef>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

// ---------------------------------------------------------------------------
// Settings & State
// ---------------------------------------------------------------------------

struct {
    bool hide_text;
    bool hide_arrows;
} g_settings;

// Set only while the desktop SysListView32 is painting (per-thread).
thread_local bool g_isDrawingDesktop = false;

// Cache of folder display names on the desktop.
std::unordered_set<std::wstring> g_folderNames;
DWORD g_lastUpdateTick = 0;

// Posted to the desktop list view to hide the arrow again once Explorer has
// finished handling a settings, theme or display change.
UINT g_reapplyArrowsMsg = 0;

// ---------------------------------------------------------------------------
// Window helpers
// ---------------------------------------------------------------------------

static bool IsDesktopFolderView(HWND hWnd) {
    WCHAR buf[64];

    if (!GetClassName(hWnd, buf, ARRAYSIZE(buf)) || _wcsicmp(buf, L"SysListView32")) return false;
    if (!GetWindowText(hWnd, buf, ARRAYSIZE(buf)) || _wcsicmp(buf, L"FolderView")) return false;

    HWND defView = GetAncestor(hWnd, GA_PARENT);
    if (!defView) return false;
    if (!GetClassName(defView, buf, ARRAYSIZE(buf)) || _wcsicmp(buf, L"SHELLDLL_DefView")) return false;

    HWND top = GetAncestor(defView, GA_PARENT);
    if (!top) return false;
    if (top == GetShellWindow()) return true;
    if (!GetClassName(top, buf, ARRAYSIZE(buf))) return false;
    return !_wcsicmp(buf, L"Progman") || !_wcsicmp(buf, L"WorkerW");
}

static HWND FindDesktopDefView() {
    HWND shell = GetShellWindow();
    HWND defView = shell ? FindWindowEx(shell, nullptr, L"SHELLDLL_DefView", nullptr) : nullptr;
    // With some wallpaper setups the desktop view lives in a WorkerW window.
    HWND worker = nullptr;
    while (!defView && (worker = FindWindowEx(nullptr, worker, L"WorkerW", nullptr))) {
        defView = FindWindowEx(worker, nullptr, L"SHELLDLL_DefView", nullptr);
    }
    return defView;
}

static HWND GetDesktopFolderView() {
    HWND defView = FindDesktopDefView();
    HWND lv = defView ? FindWindowEx(defView, nullptr, L"SysListView32", L"FolderView") : nullptr;
    if (!lv) return nullptr;

    DWORD pid = 0;
    if (!GetWindowThreadProcessId(lv, &pid) || pid != GetCurrentProcessId()) return nullptr;
    return lv;
}

static BOOL CALLBACK RedrawExplorerWindowProc(HWND hWnd, LPARAM) {
    WCHAR cls[32];
    DWORD pid = 0;
    if (GetWindowThreadProcessId(hWnd, &pid) && pid == GetCurrentProcessId() &&
        GetClassName(hWnd, cls, ARRAYSIZE(cls)) && !_wcsicmp(cls, L"CabinetWClass")) {
        RedrawWindow(hWnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
    }
    return TRUE;
}

// Repaints the desktop and open File Explorer windows.
static void RedrawIcons() {
    if (HWND desktop = GetDesktopFolderView()) {
        RedrawWindow(desktop, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE);
    }
    EnumWindows(RedrawExplorerWindowProc, 0);
}

// ---------------------------------------------------------------------------
// Folder name cache
// ---------------------------------------------------------------------------

static void UpdateFolderCache() {
    DWORD now = GetTickCount();
    if (g_lastUpdateTick != 0 && now - g_lastUpdateTick < 1000) return;
    g_lastUpdateTick = now;

    std::unordered_set<std::wstring> fresh;

    IShellFolder* pDesktop = nullptr;
    if (SUCCEEDED(SHGetDesktopFolder(&pDesktop))) {
        IEnumIDList* pEnum = nullptr;
        if (SUCCEEDED(pDesktop->EnumObjects(nullptr, SHCONTF_FOLDERS | SHCONTF_NONFOLDERS, &pEnum))) {
            LPITEMIDLIST pidl = nullptr;
            while (pEnum->Next(1, &pidl, nullptr) == S_OK) {
                SFGAOF attr = SFGAO_FOLDER | SFGAO_STREAM;
                if (SUCCEEDED(pDesktop->GetAttributesOf(1, (LPCITEMIDLIST*)&pidl, &attr)) &&
                    (attr & SFGAO_FOLDER) && !(attr & SFGAO_STREAM)) {
                    STRRET str;
                    if (SUCCEEDED(pDesktop->GetDisplayNameOf(pidl, SHGDN_NORMAL, &str))) {
                        WCHAR name[MAX_PATH];
                        if (SUCCEEDED(StrRetToBufW(&str, pidl, name, MAX_PATH))) {
                            fresh.insert(name);
                        }
                    }
                }
                CoTaskMemFree(pidl);
            }
            pEnum->Release();
        }
        pDesktop->Release();
    }

    g_folderNames = std::move(fresh);
}

static inline bool ShouldHideLabel(LPCWSTR text, int cch) {
    if (!g_settings.hide_text) return false;
    std::wstring s(text, cch == -1 ? wcslen(text) : cch);
    return g_folderNames.count(s) == 0;
}

// ---------------------------------------------------------------------------
// Text hooks
// ---------------------------------------------------------------------------

using DrawTextW_t = decltype(&DrawTextW);
DrawTextW_t DrawTextW_Original;
int WINAPI DrawTextW_Hook(HDC hdc, LPCWSTR lpchText, int cchText, LPRECT lprc, UINT format) {
    if (g_isDrawingDesktop && lpchText && ShouldHideLabel(lpchText, cchText)) {
        return DrawTextW_Original(hdc, L"", 0, lprc, format);
    }
    return DrawTextW_Original(hdc, lpchText, cchText, lprc, format);
}

using DrawThemeTextEx_t = HRESULT (WINAPI*)(HTHEME, HDC, int, int, LPCWSTR, int, DWORD, LPRECT, const void*);
DrawThemeTextEx_t DrawThemeTextEx_Original;
HRESULT WINAPI DrawThemeTextEx_Hook(HTHEME hTheme, HDC hdc, int iPartId, int iStateId,
                                    LPCWSTR pszText, int cchText, DWORD dwTextFlags,
                                    LPRECT pRect, const void* pOptions) {
    if (g_isDrawingDesktop && pszText && ShouldHideLabel(pszText, cchText)) {
        return DrawThemeTextEx_Original(hTheme, hdc, iPartId, iStateId, L"", 0,
                                        dwTextFlags, pRect, pOptions);
    }
    return DrawThemeTextEx_Original(hTheme, hdc, iPartId, iStateId, pszText, cchText,
                                    dwTextFlags, pRect, pOptions);
}

// ---------------------------------------------------------------------------
// Shortcut arrow removal
//
// Two layers, so the arrow stays gone whichever path Explorer draws it by:
// 1. The arrow image in the shell's shared icon lists (SHGetImageList) is
//    replaced in its own slot with a transparent icon. That slot belongs to
//    the overlay, so Windows never hands it to another icon.
// 2. Image list drawing is hooked: a draw that asks for the shortcut overlay
//    has it removed, and a draw of an image list's arrow image is skipped.
//    This covers the lists Explorer builds itself, e.g. for custom desktop
//    icon sizes, and arrows Windows reloads after a cache or DPI change.
// ---------------------------------------------------------------------------

#ifndef IDO_SHGIOI_LINK
#define IDO_SHGIOI_LINK 0x0FFFFFFE
#endif

static const GUID kIID_IImageList =
    {0x46eb5926, 0x582e, 0x4017, {0x9f, 0xdf, 0xe8, 0x99, 0x8d, 0xaa, 0x09, 0x50}};

// SHIL_LARGE, SHIL_SMALL, SHIL_EXTRALARGE, SHIL_SYSSMALL, SHIL_JUMBO
static const int kSystemImageLists[] = {0, 1, 2, 3, 4};

// Vtable slot of IImageList::Draw (after IUnknown's 3, Add, ReplaceIcon,
// SetOverlayImage, Replace, AddMasked).
static constexpr int kImageListDrawSlot = 8;

using SHGetImageList_t = HRESULT(WINAPI*)(int, REFIID, void**);
SHGetImageList_t g_pSHGetImageList = nullptr;

// 1-based overlay index of the shortcut arrow; 0 while unknown.
int g_linkOverlay = 0;

// Set while this mod reads or writes arrow images, so its own draw hook
// doesn't blank the arrow it is backing up.
thread_local bool g_bypassDrawHook = false;

// A blanked arrow slot and the arrow it held, so unloading can put it back.
struct ArrowSlot {
    IImageList* list;
    int index;
    HICON original;
};
std::vector<ArrowSlot> g_arrowSlots;
std::mutex g_arrowSlotsMutex;

static HICON CreateTransparentIcon(int cx, int cy) {
    if (cx <= 0 || cy <= 0) return nullptr;

    BITMAPV5HEADER bi = {};
    bi.bV5Size        = sizeof(bi);
    bi.bV5Width       = cx;
    bi.bV5Height      = cy;
    bi.bV5Planes      = 1;
    bi.bV5BitCount    = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask     = 0x00FF0000;
    bi.bV5GreenMask   = 0x0000FF00;
    bi.bV5BlueMask    = 0x000000FF;
    bi.bV5AlphaMask   = 0xFF000000;

    HDC hdc = GetDC(nullptr);
    void* bits = nullptr;
    HBITMAP hColor = CreateDIBSection(hdc, (BITMAPINFO*)&bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, hdc);
    if (!hColor) return nullptr;

    if (bits) {
        memset(bits, 0, (size_t)cx * cy * 4);
    }

    int rowBytes = ((cx + 15) / 16) * 2;
    std::vector<BYTE> maskBits((size_t)rowBytes * cy, 0xFF);
    HBITMAP hMask = CreateBitmap(cx, cy, 1, 1, maskBits.data());

    ICONINFO ii = {};
    ii.fIcon    = TRUE;
    ii.hbmColor = hColor;
    ii.hbmMask  = hMask;
    HICON hIcon = CreateIconIndirect(&ii);

    DeleteObject(hColor);
    if (hMask) DeleteObject(hMask);
    return hIcon;
}

static bool InitArrowRemoval() {
    HMODULE shell32 = GetModuleHandle(L"shell32.dll");
    if (!shell32) shell32 = LoadLibrary(L"shell32.dll");
    if (!shell32) return false;

    g_pSHGetImageList = (SHGetImageList_t)GetProcAddress(shell32, "SHGetImageList");
    auto pSHGetIconOverlayIndexW = (int(WINAPI*)(LPCWSTR, int))
        GetProcAddress(shell32, "SHGetIconOverlayIndexW");
    if (!g_pSHGetImageList || !pSHGetIconOverlayIndexW) return false;

    // Before the shell's overlay manager has started this returns -1, while the
    // image lists already map overlay 2 (share 1, link 2, slow file 3) to the
    // arrow. Fall back to 2 when the system list has an image for it.
    int overlay = pSHGetIconOverlayIndexW(nullptr, IDO_SHGIOI_LINK);
    if (overlay <= 0 || overlay > 15) {
        overlay = 0;
        IImageList* list = nullptr;
        if (SUCCEEDED(g_pSHGetImageList(0 /* SHIL_LARGE */, kIID_IImageList, (void**)&list)) &&
            list) {
            int index = -1;
            if (SUCCEEDED(list->GetOverlayImage(2, &index)) && index >= 0) overlay = 2;
            list->Release();
        }
    }
    if (overlay <= 0) return false;

    g_linkOverlay = overlay;
    return true;
}

// Replaces the arrow in each shared shell image list with a transparent icon,
// in the arrow's own slot. Safe to call again: a slot already saved is just
// blanked again (Windows may have reloaded the arrow into it).
static void BlankArrowSlots() {
    if (!g_pSHGetImageList || g_linkOverlay <= 0) return;

    std::lock_guard<std::mutex> lock(g_arrowSlotsMutex);
    g_bypassDrawHook = true;

    int blanked = 0;
    for (int shil : kSystemImageLists) {
        IImageList* list = nullptr;
        if (FAILED(g_pSHGetImageList(shil, kIID_IImageList, (void**)&list)) || !list) {
            continue;
        }

        int index = -1, cx = 0, cy = 0;
        if (SUCCEEDED(list->GetOverlayImage(g_linkOverlay, &index)) && index >= 0 &&
            SUCCEEDED(list->GetIconSize(&cx, &cy)) && cx > 0 && cy > 0) {
            bool saved = std::any_of(g_arrowSlots.begin(), g_arrowSlots.end(),
                                     [&](const ArrowSlot& s) {
                                         return s.list == list && s.index == index;
                                     });
            if (!saved) {
                HICON original = nullptr;
                if (SUCCEEDED(list->GetIcon(index, ILD_TRANSPARENT, &original)) && original) {
                    list->AddRef();
                    g_arrowSlots.push_back({list, index, original});
                }
            }

            if (HICON blank = CreateTransparentIcon(cx, cy)) {
                int replaced = -1;
                if (SUCCEEDED(list->ReplaceIcon(index, blank, &replaced))) {
                    blanked++;
                }
                DestroyIcon(blank);
            }
        }
        list->Release();
    }

    g_bypassDrawHook = false;
    Wh_Log(L"Blanked the shortcut arrow (overlay %d) in %d shell image lists",
           g_linkOverlay, blanked);
}

static void RestoreArrowSlots() {
    std::lock_guard<std::mutex> lock(g_arrowSlotsMutex);
    g_bypassDrawHook = true;

    for (auto it = g_arrowSlots.rbegin(); it != g_arrowSlots.rend(); ++it) {
        int replaced = -1;
        it->list->ReplaceIcon(it->index, it->original, &replaced);
        DestroyIcon(it->original);
        it->list->Release();
    }
    g_arrowSlots.clear();

    g_bypassDrawHook = false;
}

// -- Draw hooks --------------------------------------------------------------

static constexpr UINT kMinDrawParamsSize =
    offsetof(IMAGELISTDRAWPARAMS, fStyle) + sizeof(UINT);

static inline bool AsksForLinkOverlay(const IMAGELISTDRAWPARAMS* p) {
    return g_linkOverlay > 0 && p && p->cbSize >= kMinDrawParamsSize &&
           ((p->fStyle & ILD_OVERLAYMASK) >> 8) == (UINT)g_linkOverlay;
}

static IMAGELISTDRAWPARAMS WithoutOverlay(const IMAGELISTDRAWPARAMS* p) {
    IMAGELISTDRAWPARAMS copy = {};
    size_t size = std::min<size_t>(p->cbSize, sizeof(copy));
    memcpy(&copy, p, size);
    copy.cbSize = (DWORD)size;
    copy.fStyle &= ~ILD_OVERLAYMASK;
    return copy;
}

using ImageListDraw_fn = HRESULT(IImageList*, IMAGELISTDRAWPARAMS*);
ImageListDraw_fn* ImageListDraw_Original0;
ImageListDraw_fn* ImageListDraw_Original1;

static HRESULT HandleImageListDraw(ImageListDraw_fn* original, IImageList* list,
                                   IMAGELISTDRAWPARAMS* p) {
    if (!g_bypassDrawHook && list && g_linkOverlay > 0 && p &&
        p->cbSize >= kMinDrawParamsSize) {
        // Something drawing the list's arrow image directly: draw nothing.
        int arrowIndex = -1;
        if (p->i >= 0 && SUCCEEDED(list->GetOverlayImage(g_linkOverlay, &arrowIndex)) &&
            arrowIndex >= 0 && p->i == arrowIndex) {
            return S_OK;
        }
        if (AsksForLinkOverlay(p)) {
            IMAGELISTDRAWPARAMS copy = WithoutOverlay(p);
            return original(list, &copy);
        }
    }
    return original(list, p);
}

// Two hooks because the shell's lists and comctl32's own lists can use
// different Draw implementations.
HRESULT ImageListDraw_Hook0(IImageList* list, IMAGELISTDRAWPARAMS* p) {
    return HandleImageListDraw(ImageListDraw_Original0, list, p);
}
HRESULT ImageListDraw_Hook1(IImageList* list, IMAGELISTDRAWPARAMS* p) {
    return HandleImageListDraw(ImageListDraw_Original1, list, p);
}

using ImageList_DrawIndirect_fn = BOOL(IMAGELISTDRAWPARAMS*);
ImageList_DrawIndirect_fn* ImageList_DrawIndirect_Original;
BOOL ImageList_DrawIndirect_Hook(IMAGELISTDRAWPARAMS* p) {
    if (!g_bypassDrawHook && AsksForLinkOverlay(p)) {
        IMAGELISTDRAWPARAMS copy = WithoutOverlay(p);
        return ImageList_DrawIndirect_Original(&copy);
    }
    return ImageList_DrawIndirect_Original(p);
}

static void* GetImageListDrawFunction(IImageList* list) {
    return list ? (*reinterpret_cast<void***>(list))[kImageListDrawSlot] : nullptr;
}

static HMODULE ModuleFromAddress(const void* address) {
    HMODULE module = nullptr;
    if (address) {
        GetModuleHandleEx(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                              GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          (LPCWSTR)address, &module);
    }
    return module;
}

static bool GetModulePath(HMODULE module, WCHAR (&path)[MAX_PATH]) {
    DWORD len = module ? GetModuleFileName(module, path, MAX_PATH) : 0;
    return len > 0 && len < MAX_PATH;
}

static bool IsComctl32V6(HMODULE module) {
    WCHAR path[MAX_PATH];
    return GetModulePath(module, path) &&
           !_wcsicmp(PathFindFileName(path), L"comctl32.dll") &&
           StrStrI(path, L"\\WinSxS\\") &&
           GetProcAddress(module, "HIMAGELIST_QueryInterface");
}

// Explorer loads both comctl32 5.x (System32) and 6.x (WinSxS); image lists
// with overlays, and the list views that draw them, are 6.x.
static HMODULE FindComctl32V6() {
    using EnumModules_t = BOOL(WINAPI*)(HANDLE, HMODULE*, DWORD, LPDWORD);
    auto pEnum = (EnumModules_t)GetProcAddress(GetModuleHandle(L"kernel32.dll"),
                                               "K32EnumProcessModules");
    if (!pEnum) return nullptr;

    HMODULE modules[1024];
    DWORD needed = 0;
    if (!pEnum(GetCurrentProcess(), modules, sizeof(modules), &needed)) return nullptr;

    DWORD count = std::min<DWORD>(needed / sizeof(HMODULE), ARRAYSIZE(modules));
    for (DWORD i = 0; i < count; i++) {
        if (IsComctl32V6(modules[i])) return modules[i];
    }
    return nullptr;
}

// The Draw implementation of a fresh comctl32 6.x image list.
static void* GetComctl32DrawFunction(HMODULE comctl) {
    using Create_t  = HIMAGELIST(WINAPI*)(int, int, UINT, int, int);
    using Destroy_t = BOOL(WINAPI*)(HIMAGELIST);
    using QI_t      = HRESULT(WINAPI*)(HIMAGELIST, REFIID, void**);
    auto pCreate  = (Create_t)GetProcAddress(comctl, "ImageList_Create");
    auto pDestroy = (Destroy_t)GetProcAddress(comctl, "ImageList_Destroy");
    auto pQI      = (QI_t)GetProcAddress(comctl, "HIMAGELIST_QueryInterface");
    if (!pCreate || !pDestroy || !pQI) return nullptr;

    HIMAGELIST himl = pCreate(16, 16, ILC_COLOR32 | ILC_MASK, 1, 0);
    if (!himl) return nullptr;

    void* draw = nullptr;
    IImageList* list = nullptr;
    if (SUCCEEDED(pQI(himl, kIID_IImageList, (void**)&list)) && list) {
        draw = GetImageListDrawFunction(list);
        list->Release();
    }
    pDestroy(himl);
    return draw;
}

static void SetupArrowDrawHooks() {
    void* shellDraw = nullptr;
    IImageList* list = nullptr;
    if (SUCCEEDED(g_pSHGetImageList(0 /* SHIL_LARGE */, kIID_IImageList, (void**)&list)) &&
        list) {
        shellDraw = GetImageListDrawFunction(list);
        list->Release();
    }

    HMODULE comctl = ModuleFromAddress(shellDraw);
    if (!IsComctl32V6(comctl)) comctl = FindComctl32V6();
    void* comctlDraw = comctl ? GetComctl32DrawFunction(comctl) : nullptr;

    int hooks = 0;
    if (shellDraw) {
        hooks += WindhawkUtils::SetFunctionHook((ImageListDraw_fn*)shellDraw, ImageListDraw_Hook0,
                                                &ImageListDraw_Original0) ? 1 : 0;
    }
    if (comctlDraw && comctlDraw != shellDraw) {
        hooks += WindhawkUtils::SetFunctionHook((ImageListDraw_fn*)comctlDraw, ImageListDraw_Hook1,
                                                &ImageListDraw_Original1) ? 1 : 0;
    }
    if (comctl) {
        if (void* p = (void*)GetProcAddress(comctl, "ImageList_DrawIndirect")) {
            hooks += WindhawkUtils::SetFunctionHook((ImageList_DrawIndirect_fn*)p,
                                                    ImageList_DrawIndirect_Hook,
                                                    &ImageList_DrawIndirect_Original) ? 1 : 0;
        }
    }

    WCHAR path[MAX_PATH] = L"";
    GetModulePath(ModuleFromAddress(shellDraw), path);
    Wh_Log(L"Draw hooks: %d (shell list Draw in %s, comctl32 6.x %s)", hooks, path,
           comctl ? L"found" : L"not found");
}

// ---------------------------------------------------------------------------
// Subclass
// ---------------------------------------------------------------------------

LRESULT CALLBACK DesktopListSubclass(HWND hWnd, UINT uMsg, WPARAM wParam,
                                     LPARAM lParam, DWORD_PTR dwRefData) {
    if (g_reapplyArrowsMsg && uMsg == g_reapplyArrowsMsg) {
        if (g_settings.hide_arrows) {
            BlankArrowSlots();
            RedrawWindow(hWnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE);
        }
        return 0;
    }

    switch (uMsg) {
        case WM_SETTINGCHANGE:
        case WM_THEMECHANGED:
        case WM_DISPLAYCHANGE:
        case WM_DPICHANGED_AFTERPARENT:
            // Posted, so it runs after Explorer has rebuilt anything it needs to.
            if (g_settings.hide_arrows && g_reapplyArrowsMsg) {
                PostMessage(hWnd, g_reapplyArrowsMsg, 0, 0);
            }
            break;
    }

    if (uMsg == WM_PAINT && g_settings.hide_text) {
        UpdateFolderCache();
        g_isDrawingDesktop = true;
        LRESULT res = DefSubclassProc(hWnd, uMsg, wParam, lParam);
        g_isDrawingDesktop = false;
        return res;
    }

    return DefSubclassProc(hWnd, uMsg, wParam, lParam);
}

// ---------------------------------------------------------------------------
// Main Hooks
// ---------------------------------------------------------------------------

using CreateWindowExW_t = decltype(&CreateWindowExW);
CreateWindowExW_t CreateWindowExW_Original;
HWND WINAPI CreateWindowExW_Hook(DWORD dwExStyle, LPCWSTR lpClassName, LPCWSTR lpWindowName,
                                 DWORD dwStyle, int X, int Y, int nWidth, int nHeight,
                                 HWND hWndParent, HMENU hMenu, HINSTANCE hInstance, PVOID lpParam) {
    HWND hWnd = CreateWindowExW_Original(dwExStyle, lpClassName, lpWindowName, dwStyle,
                                         X, Y, nWidth, nHeight, hWndParent, hMenu,
                                         hInstance, lpParam);
    if (hWnd && IsDesktopFolderView(hWnd)) {
        WindhawkUtils::SetWindowSubclassFromAnyThread(hWnd, DesktopListSubclass, 0);
        if (g_settings.hide_arrows && g_reapplyArrowsMsg) {
            PostMessage(hWnd, g_reapplyArrowsMsg, 0, 0);
        }
    }
    return hWnd;
}

void LoadSettings() {
    g_settings.hide_text = Wh_GetIntSetting(L"hide_text") != 0;
    g_settings.hide_arrows = Wh_GetIntSetting(L"hide_arrows") != 0;
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

BOOL Wh_ModInit() {
    LoadSettings();
    g_reapplyArrowsMsg = RegisterWindowMessage(L"HideDesktopIconText_ReapplyArrows");

    WindhawkUtils::SetFunctionHook(CreateWindowExW, CreateWindowExW_Hook, &CreateWindowExW_Original);

    if (HMODULE hUser32 = GetModuleHandle(L"user32.dll")) {
        if (auto p = (DrawTextW_t)GetProcAddress(hUser32, "DrawTextW"))
            WindhawkUtils::SetFunctionHook(p, DrawTextW_Hook, &DrawTextW_Original);
    }

    if (HMODULE hUxTheme = GetModuleHandle(L"uxtheme.dll")) {
        if (auto p = (DrawThemeTextEx_t)GetProcAddress(hUxTheme, "DrawThemeTextEx"))
            WindhawkUtils::SetFunctionHook(p, DrawThemeTextEx_Hook, &DrawThemeTextEx_Original);
    }

    if (g_settings.hide_arrows) {
        if (InitArrowRemoval()) {
            SetupArrowDrawHooks();
            BlankArrowSlots();
        } else {
            Wh_Log(L"Shortcut arrow overlay not found; arrows left as they are");
        }
    }

    return TRUE;
}

void Wh_ModAfterInit() {
    if (HWND hDesktop = GetDesktopFolderView()) {
        WindhawkUtils::SetWindowSubclassFromAnyThread(hDesktop, DesktopListSubclass, 0);
        if (g_settings.hide_arrows && g_reapplyArrowsMsg) {
            PostMessage(hDesktop, g_reapplyArrowsMsg, 0, 0);
        }
        if (g_settings.hide_text) {
            int count = ListView_GetItemCount(hDesktop);
            if (count > 0) {
                ListView_RedrawItems(hDesktop, 0, count - 1);
            }
        }
    }
    RedrawIcons();
}

void Wh_ModUninit() {
    if (HWND hDesktop = GetDesktopFolderView()) {
        WindhawkUtils::RemoveWindowSubclassFromAnyThread(hDesktop, DesktopListSubclass);
    }
    RestoreArrowSlots();
    RedrawIcons();
}

BOOL Wh_ModSettingsChanged(BOOL* bReload) {
    *bReload = TRUE;
    return TRUE;
}
