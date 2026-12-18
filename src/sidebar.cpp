#include "sidebar.h"
#include "app.h"
#include "canvas.h"
#include <vector>
#include <map>
#include <cmath>
#include <algorithm>
#include <dwmapi.h>
#include <uxtheme.h>

static const int MAX_THUMB_WIDTH = 160;
static const int MAX_THUMB_HEIGHT = 198;
static const int ITEM_BOTTOM_LABEL_H = 38;

static int g_scrollY = 0;
static double g_sideWheelAccumY = 0.0;
static HFONT g_hSidebarFont = NULL;
static HFONT g_hSidebarBoldFont = NULL;
static std::map<int, HBITMAP> g_thumbCache;

static int g_dragSrc = -1;
static int g_dragDest = -1;
static bool g_isDragging = false;
static bool g_isDragInside = false;
static bool g_pendingSingleSelect = false;
static POINT g_dragStartPt = { 0, 0 };

// Interactive Minimap drag state
static bool g_isMinimapDragging = false;
static int g_minimapPageIdx = -1;
static int g_minimapOffsetX = 0;
static int g_minimapOffsetY = 0;

// Card hover tracking state
static int g_hoveredPageIdx = -1;
static bool g_isHoverTracking = false;

// Sidebar width resize drag state
static bool g_isResizingSidebar = false;
static int g_resizeStartX = 0;
static int g_resizeStartW = 220;

static void ComputeMaxThumbBounds(int clientW, int& outMaxW, int& outMaxH) {
    // At clientW == 64 (25% min): 40x50px (under 100p-144p); at clientW == 220 (100%): 160x198px
    outMaxW = std::max(40, (int)std::round(40.0 + (double)(clientW - 64) * (120.0 / 156.0)));
    outMaxH = std::max(50, (int)std::round((double)outMaxW * (198.0 / 160.0)));
}

struct SidebarItemLayout {
    int itemTop;     // Y offset of paper top in scroll coordinates
    int thumbX;      // X offset in client coordinates
    int thumbW;      // Dynamic thumbnail width
    int thumbH;      // Dynamic thumbnail height
    int slotHeight;  // Full slot height including label + spacing
};

static void ComputeSidebarLayout(const PDFApp& app, int clientW, std::vector<SidebarItemLayout>& outItems, int& outTotalH) {
    outItems.clear();
    const auto& pages = app.GetActivePages();
    int totalPages = (int)pages.size();
    outItems.reserve(totalPages);

    int maxThumbW = MAX_THUMB_WIDTH, maxThumbH = MAX_THUMB_HEIGHT;
    ComputeMaxThumbBounds(clientW, maxThumbW, maxThumbH);

    int curY = 10;
    for (int i = 0; i < totalPages; ++i) {
        double ptW = std::max(1.0, pages[i].widthPt);
        double ptH = std::max(1.0, pages[i].heightPt);
        double scale = std::min((double)maxThumbW / ptW, (double)maxThumbH / ptH);
        int thumbW = std::max(24, (int)std::round(ptW * scale));
        int thumbH = std::max(24, (int)std::round(ptH * scale));
        int thumbX = std::max(10, (clientW - thumbW) / 2);
        int slotH = thumbH + ITEM_BOTTOM_LABEL_H;

        outItems.push_back({ curY, thumbX, thumbW, thumbH, slotH });
        curY += slotH;
    }
    outTotalH = (totalPages > 0) ? (curY + 10) : 0;
}

static int HitTestSidebarPage(const std::vector<SidebarItemLayout>& items, int docY) {
    for (size_t i = 0; i < items.size(); ++i) {
        if (docY >= items[i].itemTop - 4 && docY < items[i].itemTop + items[i].slotHeight - 4) {
            return (int)i;
        }
    }
    return -1;
}

static int HitTestDragDest(const std::vector<SidebarItemLayout>& items, int docY) {
    for (size_t i = 0; i < items.size(); ++i) {
        int midY = items[i].itemTop + items[i].thumbH / 2;
        if (docY < midY) {
            return (int)i;
        }
    }
    return (int)items.size();
}

static bool ComputeActiveMinimapRect(const PDFApp& app, int pageIdx, const SidebarItemLayout& item, int scrollY,
    RECT& outMinimapRc, bool& outIsPartial) {
    outIsPartial = false;
    HWND hCanvas = app.GetCanvasWindow();
    if (!hCanvas) return false;
    const auto& canvasPages = app.GetPages();
    if (pageIdx < 0 || pageIdx >= (int)canvasPages.size()) return false;

    int canvasScrollX = 0, canvasScrollY = 0, canvasW = 0, canvasH = 0;
    ContinuousCanvas::GetViewportInfo(hCanvas, canvasScrollX, canvasScrollY, canvasW, canvasH);
    if (canvasW <= 0 || canvasH <= 0) return false;

    const PageInfo& p = canvasPages[pageIdx];
    if (p.displayW <= 0 || p.displayH <= 0) return false;

    int maxDispW = app.GetMaxDisplayWidth();
    int totalW = maxDispW + 40;
    int pageScreenX = (totalW <= canvasW)
        ? std::max(20, (canvasW - p.displayW) / 2)
        : (20 + (maxDispW - p.displayW) / 2 - canvasScrollX);

    double leftFrac = std::clamp((double)(0 - pageScreenX) / (double)p.displayW, 0.0, 1.0);
    double rightFrac = std::clamp((double)(canvasW - pageScreenX) / (double)p.displayW, 0.0, 1.0);
    double topFrac = std::clamp((double)(canvasScrollY - p.layoutTop) / (double)p.displayH, 0.0, 1.0);
    double botFrac = std::clamp((double)(canvasScrollY + canvasH - p.layoutTop) / (double)p.displayH, 0.0, 1.0);

    if (rightFrac <= leftFrac || botFrac <= topFrac) return false;

    outIsPartial = ((rightFrac - leftFrac) < 0.99 || (botFrac - topFrac) < 0.99);

    int paperLeft = item.thumbX;
    int paperTop = item.itemTop - scrollY;
    int mx1 = paperLeft + (int)std::round(leftFrac * item.thumbW);
    int mx2 = paperLeft + (int)std::round(rightFrac * item.thumbW);
    int my1 = paperTop + (int)std::round(topFrac * item.thumbH);
    int my2 = paperTop + (int)std::round(botFrac * item.thumbH);

    // Ensure at least a 6x6 visible outline even at 600% zoom
    if (mx2 - mx1 < 6) {
        int cx = (mx1 + mx2) / 2;
        mx1 = std::max(paperLeft, cx - 3);
        mx2 = std::min(paperLeft + item.thumbW, mx1 + 6);
        if (mx2 - mx1 < 6) mx1 = std::max(paperLeft, mx2 - 6);
    }
    if (my2 - my1 < 6) {
        int cy = (my1 + my2) / 2;
        my1 = std::max(paperTop, cy - 3);
        my2 = std::min(paperTop + item.thumbH, my1 + 6);
        if (my2 - my1 < 6) my1 = std::max(paperTop, my2 - 6);
    }

    outMinimapRc = { mx1, my1, mx2, my2 };
    return true;
}

static const UINT_PTR TIMER_ID_AUTOSCROLL = 2001;
static UINT_PTR g_autoScrollTimer = 0;
static int g_autoScrollDelta = 0;

static void StopAutoScroll(HWND hWnd) {
    if (g_autoScrollTimer != 0) {
        KillTimer(hWnd, g_autoScrollTimer);
        g_autoScrollTimer = 0;
        g_autoScrollDelta = 0;
    }
}

static void StartAutoScroll(HWND hWnd, int delta) {
    g_autoScrollDelta = delta;
    if (g_autoScrollTimer == 0) {
        g_autoScrollTimer = SetTimer(hWnd, TIMER_ID_AUTOSCROLL, 30, NULL);
    }
}

struct MovePosDialogState {
    int totalPages;
    int targetPage;
    bool confirmed;
    HWND hEdit;
};

static LRESULT CALLBACK MovePosDlgProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    MovePosDialogState* state = (MovePosDialogState*)GetWindowLongPtrW(hWnd, GWLP_USERDATA);
    switch (msg) {
    case WM_CREATE: {
        CREATESTRUCT* cs = (CREATESTRUCT*)lParam;
        state = (MovePosDialogState*)cs->lpCreateParams;
        SetWindowLongPtrW(hWnd, GWLP_USERDATA, (LONG_PTR)state);

        bool isDark = PDFApp::Instance().IsDarkMode();
        BOOL useDark = isDark ? TRUE : FALSE;
        if (FAILED(DwmSetWindowAttribute(hWnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &useDark, sizeof(useDark)))) {
            DwmSetWindowAttribute(hWnd, 19 /* DWMWA_USE_IMMERSIVE_DARK_MODE_BEFORE_20H1 */, &useDark, sizeof(useDark));
        }
        COLORREF captionColor = isDark ? RGB(26, 26, 28) : RGB(244, 244, 245);
        COLORREF captionText = isDark ? RGB(244, 244, 245) : RGB(24, 24, 27);
        DwmSetWindowAttribute(hWnd, 35, &captionColor, sizeof(captionColor));
        DwmSetWindowAttribute(hWnd, 36, &captionText, sizeof(captionText));
        DWORD roundPref = 2; // DWMWCP_ROUND
        DwmSetWindowAttribute(hWnd, 33, &roundPref, sizeof(roundPref));
        SetWindowPos(hWnd, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED | SWP_NOACTIVATE);

        HFONT hFont = CreateFontW(15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");

        std::wstring prompt = L"Enter the target page number (1 - " + std::to_wstring(state->totalPages) + L"):";
        HWND hLbl = CreateWindowW(L"STATIC", prompt.c_str(), WS_CHILD | WS_VISIBLE,
            20, 20, 280, 22, hWnd, NULL, cs->hInstance, NULL);
        SendMessageW(hLbl, WM_SETFONT, (WPARAM)hFont, TRUE);

        state->hEdit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", std::to_wstring(state->targetPage).c_str(),
            WS_CHILD | WS_VISIBLE | ES_NUMBER | ES_CENTER | WS_TABSTOP,
            20, 48, 280, 26, hWnd, (HMENU)101, cs->hInstance, NULL);
        SendMessageW(state->hEdit, WM_SETFONT, (WPARAM)hFont, TRUE);
        SendMessageW(state->hEdit, EM_SETSEL, 0, -1);

        HWND hBtnOk = CreateWindowW(L"BUTTON", L"OK", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | WS_TABSTOP,
            105, 88, 90, 28, hWnd, (HMENU)IDOK, cs->hInstance, NULL);
        SendMessageW(hBtnOk, WM_SETFONT, (WPARAM)hFont, TRUE);

        HWND hBtnCancel = CreateWindowW(L"BUTTON", L"Cancel", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | WS_TABSTOP,
            205, 88, 90, 28, hWnd, (HMENU)IDCANCEL, cs->hInstance, NULL);
        SendMessageW(hBtnCancel, WM_SETFONT, (WPARAM)hFont, TRUE);

        SetFocus(state->hEdit);
        return 0;
    }

    case WM_ERASEBKGND: {
        HDC hdc = (HDC)wParam;
        RECT rc;
        GetClientRect(hWnd, &rc);
        bool isDark = PDFApp::Instance().IsDarkMode();
        HBRUSH hBr = CreateSolidBrush(isDark ? RGB(26, 26, 28) : RGB(244, 244, 245));
        FillRect(hdc, &rc, hBr);
        DeleteObject(hBr);
        return 1;
    }

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hWnd, &ps);
        RECT rc;
        GetClientRect(hWnd, &rc);
        bool isDark = PDFApp::Instance().IsDarkMode();
        HBRUSH hBr = CreateSolidBrush(isDark ? RGB(26, 26, 28) : RGB(244, 244, 245));
        FillRect(hdc, &rc, hBr);
        DeleteObject(hBr);
        EndPaint(hWnd, &ps);
        return 0;
    }

    case WM_CTLCOLORDLG: {
        bool isDark = PDFApp::Instance().IsDarkMode();
        static HBRUSH hBrDark = CreateSolidBrush(RGB(26, 26, 28));
        static HBRUSH hBrLight = CreateSolidBrush(RGB(244, 244, 245));
        return (LRESULT)(isDark ? hBrDark : hBrLight);
    }

    case WM_CTLCOLORSTATIC: {
        HDC hdcStatic = (HDC)wParam;
        bool isDark = PDFApp::Instance().IsDarkMode();
        SetBkMode(hdcStatic, TRANSPARENT);
        COLORREF textCol = isDark ? RGB(228, 228, 231) : RGB(24, 24, 27);
        SetTextColor(hdcStatic, textCol);
        static HBRUSH hBrDark = CreateSolidBrush(RGB(26, 26, 28));
        static HBRUSH hBrLight = CreateSolidBrush(RGB(244, 244, 245));
        return (LRESULT)(isDark ? hBrDark : hBrLight);
    }

    case WM_CTLCOLOREDIT: {
        HDC hdcEdit = (HDC)wParam;
        bool isDark = PDFApp::Instance().IsDarkMode();
        COLORREF bgCol = isDark ? RGB(39, 39, 42) : RGB(255, 255, 255);
        COLORREF textCol = isDark ? RGB(244, 244, 245) : RGB(24, 24, 27);
        SetTextColor(hdcEdit, textCol);
        SetBkColor(hdcEdit, bgCol);
        static HBRUSH hBrDark = CreateSolidBrush(RGB(39, 39, 42));
        static HBRUSH hBrLight = CreateSolidBrush(RGB(255, 255, 255));
        return (LRESULT)(isDark ? hBrDark : hBrLight);
    }

    case WM_DRAWITEM: {
        LPDRAWITEMSTRUCT dis = (LPDRAWITEMSTRUCT)lParam;
        if (!dis) break;
        bool isDark = PDFApp::Instance().IsDarkMode();
        bool isPressed = (dis->itemState & ODS_SELECTED) != 0;
        bool isOk = (dis->CtlID == IDOK);

        // Fill background with dialog bg first to eliminate corner artifacts
        COLORREF dlgBg = isDark ? RGB(26, 26, 28) : RGB(244, 244, 245);
        HBRUSH hBrDlgBg = CreateSolidBrush(dlgBg);
        FillRect(dis->hDC, &dis->rcItem, hBrDlgBg);
        DeleteObject(hBrDlgBg);

        COLORREF btnBg, borderCol, textCol;
        if (isOk) {
            btnBg = isPressed ? RGB(29, 78, 216) : RGB(37, 99, 235);
            borderCol = isPressed ? RGB(29, 78, 216) : RGB(59, 130, 246);
            textCol = RGB(255, 255, 255);
        } else {
            if (isDark) {
                btnBg = isPressed ? RGB(24, 24, 27) : RGB(39, 39, 42);
                borderCol = RGB(63, 63, 70);
                textCol = RGB(228, 228, 231);
            } else {
                btnBg = isPressed ? RGB(228, 228, 231) : RGB(244, 244, 245);
                borderCol = RGB(212, 212, 216);
                textCol = RGB(24, 24, 27);
            }
        }

        HBRUSH hBr = CreateSolidBrush(btnBg);
        HPEN hPen = CreatePen(PS_SOLID, 1, borderCol);
        HBRUSH hOldBr = (HBRUSH)SelectObject(dis->hDC, hBr);
        HPEN hOldPen = (HPEN)SelectObject(dis->hDC, hPen);
        RoundRect(dis->hDC, dis->rcItem.left, dis->rcItem.top, dis->rcItem.right, dis->rcItem.bottom, 6, 6);
        SelectObject(dis->hDC, hOldBr);
        SelectObject(dis->hDC, hOldPen);
        DeleteObject(hBr);
        DeleteObject(hPen);

        WCHAR text[32] = { 0 };
        GetWindowTextW(dis->hwndItem, text, 32);
        SetBkMode(dis->hDC, TRANSPARENT);
        SetTextColor(dis->hDC, textCol);
        DrawTextW(dis->hDC, text, -1, &dis->rcItem, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        return TRUE;
    }
    case WM_COMMAND: {
        int id = LOWORD(wParam);
        if (id == IDOK) {
            WCHAR buf[32] = { 0 };
            GetWindowTextW(state->hEdit, buf, 32);
            int val = _wtoi(buf);
            if (val >= 1 && val <= state->totalPages) {
                state->targetPage = val;
                state->confirmed = true;
                DestroyWindow(hWnd);
            } else {
                std::wstring err = L"Invalid page number! Please enter a number between 1 and " + std::to_wstring(state->totalPages);
                MessageBoxW(hWnd, err.c_str(), L"Error", MB_OK | MB_ICONWARNING);
                SetFocus(state->hEdit);
                SendMessageW(state->hEdit, EM_SETSEL, 0, -1);
            }
        } else if (id == IDCANCEL) {
            state->confirmed = false;
            DestroyWindow(hWnd);
        }
        return 0;
    }
    case WM_CLOSE:
        state->confirmed = false;
        DestroyWindow(hWnd);
        return 0;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

static bool ShowMoveToPositionDialog(HWND hParent, int totalPages, int currentFirstPage, int& outTargetPage) {
    static bool registered = false;
    HINSTANCE hInst = GetModuleHandleW(NULL);
    if (!registered) {
        WNDCLASSEXW wc = { sizeof(WNDCLASSEXW) };
        wc.lpfnWndProc = MovePosDlgProc;
        wc.hInstance = hInst;
        wc.lpszClassName = L"FeathrPDFMovePosDlgClass";
        wc.hCursor = LoadCursor(NULL, IDC_ARROW);
        wc.hbrBackground = NULL;
        RegisterClassExW(&wc);
        registered = true;
    }

    MovePosDialogState state;
    state.totalPages = totalPages;
    state.targetPage = currentFirstPage;
    state.confirmed = false;
    state.hEdit = NULL;

    RECT rcParent;
    GetWindowRect(hParent, &rcParent);
    int dlgW = 340;
    int dlgH = 168;
    int x = rcParent.left + (rcParent.right - rcParent.left - dlgW) / 2;
    int y = rcParent.top + (rcParent.bottom - rcParent.top - dlgH) / 2;

    HWND hDlg = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_TOPMOST, L"FeathrPDFMovePosDlgClass",
        L"Move to Position",
        WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
        x, y, dlgW, dlgH, hParent, NULL, hInst, &state);

    if (!hDlg) return false;

    EnableWindow(hParent, FALSE);

    MSG msg;
    while (IsWindow(hDlg) && GetMessageW(&msg, NULL, 0, 0)) {
        if (msg.message == WM_KEYDOWN) {
            if (msg.wParam == VK_RETURN) {
                SendMessageW(hDlg, WM_COMMAND, MAKEWPARAM(IDOK, 0), 0);
                continue;
            } else if (msg.wParam == VK_ESCAPE) {
                SendMessageW(hDlg, WM_COMMAND, MAKEWPARAM(IDCANCEL, 0), 0);
                continue;
            }
        }
        if (!IsDialogMessageW(hDlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    EnableWindow(hParent, TRUE);
    SetFocus(hParent);

    if (state.confirmed) {
        outTargetPage = state.targetPage;
        return true;
    }
    return false;
}

static void UpdateSidebarScroll(HWND hWnd) {
    PDFApp& app = PDFApp::Instance();
    RECT rc;
    GetClientRect(hWnd, &rc);
    int clientW = rc.right - rc.left;
    int clientH = rc.bottom - rc.top;

    std::vector<SidebarItemLayout> items;
    int totalH = 0;
    ComputeSidebarLayout(app, clientW, items, totalH);

    SCROLLINFO si = { sizeof(SCROLLINFO) };
    si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
    si.nMin = 0;
    si.nMax = totalH;
    si.nPage = clientH;
    si.nPos = g_scrollY;
    SetScrollInfo(hWnd, SB_VERT, &si, TRUE);

    if (g_scrollY + clientH > totalH) {
        g_scrollY = std::max(0, totalH - clientH);
        SetScrollPos(hWnd, SB_VERT, g_scrollY, TRUE);
    }
}

void NavigationSidebar::ScrollToPage(HWND hSidebar, int pageIdx) {
    if (!hSidebar) return;
    PDFApp& app = PDFApp::Instance();
    RECT rc;
    GetClientRect(hSidebar, &rc);
    int clientW = rc.right - rc.left;
    int clientH = rc.bottom - rc.top;
    if (clientH <= 0) return;

    std::vector<SidebarItemLayout> items;
    int totalH = 0;
    ComputeSidebarLayout(app, clientW, items, totalH);
    if (pageIdx < 0 || pageIdx >= (int)items.size()) return;

    int maxScrollY = std::max(0, totalH - clientH);
    int itemTop = items[pageIdx].itemTop;
    int itemBottom = itemTop + items[pageIdx].slotHeight - 10;

    int newScrollY = g_scrollY;
    if (itemTop < g_scrollY) {
        newScrollY = std::max(0, itemTop - 10);
    } else if (itemBottom > g_scrollY + clientH) {
        newScrollY = std::min(maxScrollY, itemBottom + 10 - clientH);
    }

    if (newScrollY != g_scrollY) {
        g_scrollY = newScrollY;
        UpdateSidebarScroll(hSidebar);
        InvalidateRect(hSidebar, NULL, FALSE);
    }
}

void NavigationSidebar::ClearCache() {
    for (auto& pair : g_thumbCache) {
        if (pair.second) {
            DeleteObject(pair.second);
        }
    }
    g_thumbCache.clear();
}

void NavigationSidebar::InvalidatePageThumbnail(HWND hSidebar, int pageIdx) {
    auto it = g_thumbCache.find(pageIdx);
    if (it != g_thumbCache.end()) {
        if (it->second) {
            DeleteObject(it->second);
        }
        g_thumbCache.erase(it);
    }
    if (hSidebar) {
        InvalidateRect(hSidebar, NULL, TRUE);
        UpdateWindow(hSidebar);
    }
}

void NavigationSidebar::PruneThumbnails(HWND hSidebar) {
    if (!hSidebar) return;
    RECT rc;
    GetClientRect(hSidebar, &rc);
    int clientW = rc.right - rc.left;
    int clientH = rc.bottom - rc.top;

    std::vector<SidebarItemLayout> items;
    int totalH = 0;
    ComputeSidebarLayout(PDFApp::Instance(), clientW, items, totalH);

    int firstVisible = (int)items.size();
    int lastVisible = -1;
    for (int i = 0; i < (int)items.size(); ++i) {
        int top = items[i].itemTop;
        int bot = top + items[i].slotHeight;
        if (bot >= g_scrollY && top <= g_scrollY + clientH) {
            if (i < firstVisible) firstVisible = i;
            if (i > lastVisible) lastVisible = i;
        }
    }

    for (auto it = g_thumbCache.begin(); it != g_thumbCache.end(); ) {
        if (it->first < firstVisible - 2 || it->first > lastVisible + 2) {
            if (it->second) DeleteObject(it->second);
            it = g_thumbCache.erase(it);
        } else {
            ++it;
        }
    }
}

void NavigationSidebar::InvalidateThumbnails(HWND hSidebar) {
    ClearCache();
    if (hSidebar) {
        UpdateSidebarScroll(hSidebar);
        InvalidateRect(hSidebar, NULL, TRUE);
        UpdateWindow(hSidebar);
    }
}

static LRESULT CALLBACK SidebarWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    PDFApp& app = PDFApp::Instance();

    switch (msg) {
    case WM_ERASEBKGND:
        return 1; // Prevent background erasing flicker on Intel Iris Xe

    case WM_CREATE: {
        if (!g_hSidebarFont) {
            g_hSidebarFont = CreateFontW(13, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
            g_hSidebarBoldFont = CreateFontW(13, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
        }
        return 0;
    }

    case WM_SIZE: {
        UpdateSidebarScroll(hWnd);
        InvalidateRect(hWnd, NULL, FALSE);
        return 0;
    }

    case WM_VSCROLL: {
        int action = LOWORD(wParam);
        RECT rc;
        GetClientRect(hWnd, &rc);
        int clientW = rc.right - rc.left;
        int clientH = rc.bottom - rc.top;
        std::vector<SidebarItemLayout> items;
        int totalH = 0;
        ComputeSidebarLayout(app, clientW, items, totalH);

        switch (action) {
        case SB_LINEUP: g_scrollY -= 30; break;
        case SB_LINEDOWN: g_scrollY += 30; break;
        case SB_PAGEUP: g_scrollY -= clientH; break;
        case SB_PAGEDOWN: g_scrollY += clientH; break;
        case SB_THUMBTRACK:
        case SB_THUMBPOSITION:
            g_scrollY = HIWORD(wParam);
            break;
        }

        g_scrollY = std::max(0, std::min(g_scrollY, std::max(0, totalH - clientH)));
        SetScrollPos(hWnd, SB_VERT, g_scrollY, TRUE);
        InvalidateRect(hWnd, NULL, FALSE);
        return 0;
    }

    case WM_MOUSEWHEEL: {
        short delta = GET_WHEEL_DELTA_WPARAM(wParam);
        g_sideWheelAccumY += (double)delta;
        double pixelDelta = g_sideWheelAccumY * (80.0 / 120.0);
        if (std::abs(pixelDelta) >= 1.0) {
            int moveY = (int)pixelDelta;
            g_sideWheelAccumY -= ((double)moveY * (120.0 / 80.0));

            RECT rc;
            GetClientRect(hWnd, &rc);
            int clientW = rc.right - rc.left;
            int clientH = rc.bottom - rc.top;
            std::vector<SidebarItemLayout> items;
            int totalH = 0;
            ComputeSidebarLayout(app, clientW, items, totalH);
            int maxScrollY = std::max(0, totalH - clientH);

            int targetY = g_scrollY - moveY;
            if (targetY <= 0 || targetY >= maxScrollY) {
                g_sideWheelAccumY = 0.0;
            }
            g_scrollY = std::max(0, std::min(targetY, maxScrollY));
            SetScrollPos(hWnd, SB_VERT, g_scrollY, TRUE);
            InvalidateRect(hWnd, NULL, FALSE);
        }
        return 0;
    }

    case WM_TIMER: {
        if (wParam == TIMER_ID_AUTOSCROLL) {
            if (!g_isDragging || !g_isDragInside || g_autoScrollDelta == 0) {
                StopAutoScroll(hWnd);
                return 0;
            }

            RECT rc;
            GetClientRect(hWnd, &rc);
            int clientW = rc.right - rc.left;
            int clientH = rc.bottom - rc.top;
            std::vector<SidebarItemLayout> items;
            int totalH = 0;
            ComputeSidebarLayout(app, clientW, items, totalH);
            int maxScrollY = std::max(0, totalH - clientH);

            int prevScrollY = g_scrollY;
            g_scrollY = std::max(0, std::min(maxScrollY, g_scrollY + g_autoScrollDelta));

            if (g_scrollY != prevScrollY) {
                SetScrollPos(hWnd, SB_VERT, g_scrollY, TRUE);

                // Update g_dragDest with new scroll offset in real-time
                POINT curPt;
                GetCursorPos(&curPt);
                ScreenToClient(hWnd, &curPt);

                int hoverY = std::max(0, (int)curPt.y + g_scrollY);
                g_dragDest = HitTestDragDest(items, hoverY);

                InvalidateRect(hWnd, NULL, FALSE);
            }
            return 0;
        }
        break;
    }

    case WM_SETCURSOR: {
        if (g_isResizingSidebar) {
            SetCursor(LoadCursor(NULL, IDC_SIZEWE));
            return TRUE;
        }
        if (LOWORD(lParam) == HTCLIENT) {
            RECT rcClient;
            GetClientRect(hWnd, &rcClient);
            POINT pt;
            GetCursorPos(&pt);
            ScreenToClient(hWnd, &pt);
            if (pt.x >= (rcClient.right - rcClient.left) - 6) {
                SetCursor(LoadCursor(NULL, IDC_SIZEWE));
                return TRUE;
            }
        }
        if (g_isMinimapDragging) {
            SetCursor(LoadCursor(NULL, IDC_SIZEALL));
            return TRUE;
        }
        if (g_isDragging) {
            if (g_isDragInside) {
                SetCursor(LoadCursor(NULL, IDC_ARROW));
            } else {
                SetCursor(LoadCursor(NULL, IDC_NO));
            }
            return TRUE;
        }
        break;
    }

    case WM_CAPTURECHANGED: {
        if (g_isResizingSidebar && (HWND)lParam != hWnd) {
            g_isResizingSidebar = false;
            NavigationSidebar::ClearCache();
            InvalidateRect(hWnd, NULL, FALSE);
        }
        if (g_isMinimapDragging && (HWND)lParam != hWnd) {
            g_isMinimapDragging = false;
            g_minimapPageIdx = -1;
            InvalidateRect(hWnd, NULL, FALSE);
        }
        if (g_isDragging && (HWND)lParam != hWnd) {
            StopAutoScroll(hWnd);
            g_isDragging = false;
            g_isDragInside = false;
            g_dragSrc = -1;
            g_dragDest = -1;
            g_pendingSingleSelect = false;
            InvalidateRect(hWnd, NULL, FALSE);
        }
        return 0;
    }

    case WM_DESTROY: {
        StopAutoScroll(hWnd);
        g_hoveredPageIdx = -1;
        g_isHoverTracking = false;
        break;
    }

    case WM_KEYDOWN: {
        if (wParam == VK_ESCAPE && g_isMinimapDragging) {
            ReleaseCapture();
            g_isMinimapDragging = false;
            g_minimapPageIdx = -1;
            SetCursor(LoadCursor(NULL, IDC_ARROW));
            InvalidateRect(hWnd, NULL, FALSE);
            return 0;
        }
        if (wParam == VK_ESCAPE && g_isDragging) {
            ReleaseCapture();
            StopAutoScroll(hWnd);
            g_isDragging = false;
            g_isDragInside = false;
            g_dragSrc = -1;
            g_dragDest = -1;
            g_pendingSingleSelect = false;
            SetCursor(LoadCursor(NULL, IDC_ARROW));
            InvalidateRect(hWnd, NULL, FALSE);
            return 0;
        }
        if (wParam == VK_DELETE) {
            app.DeleteSelectedPages();
            return 0;
        } else if ((wParam == 'C' || wParam == 'c') && (GetKeyState(VK_CONTROL) & 0x8000)) {
            app.CopySelectedPages();
            return 0;
        } else if ((wParam == 'V' || wParam == 'v') && (GetKeyState(VK_CONTROL) & 0x8000)) {
            app.PastePages();
            return 0;
        } else if (wParam == 'A' && (GetKeyState(VK_CONTROL) & 0x8000)) {
            app.SelectAllPages();
            InvalidateRect(hWnd, NULL, FALSE);
            return 0;
        } else if (wParam == VK_UP && (GetKeyState(VK_MENU) & 0x8000)) { // Alt + Up
            app.MoveSelectedPagesUp();
            return 0;
        } else if (wParam == VK_DOWN && (GetKeyState(VK_MENU) & 0x8000)) { // Alt + Down
            app.MoveSelectedPagesDown();
            return 0;
        }
        break;
    }

    case WM_LBUTTONDOWN: {
        SetFocus(hWnd);
        int x = (short)LOWORD(lParam);
        int y = (short)HIWORD(lParam);
        RECT rcClient;
        GetClientRect(hWnd, &rcClient);
        int clientW = rcClient.right - rcClient.left;

        if (x >= clientW - 6) {
            POINT ptScreen = { x, y };
            ClientToScreen(hWnd, &ptScreen);
            g_isResizingSidebar = true;
            g_resizeStartX = ptScreen.x;
            g_resizeStartW = clientW;
            SetCapture(hWnd);
            SetCursor(LoadCursor(NULL, IDC_SIZEWE));
            return 0;
        }

        std::vector<SidebarItemLayout> items;
        int totalH = 0;
        ComputeSidebarLayout(app, clientW, items, totalH);
        int clickedIdx = HitTestSidebarPage(items, y + g_scrollY);
        int totalPages = (int)items.size();

        if (clickedIdx >= 0 && clickedIdx < totalPages) {
            bool isShift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            bool isCtrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;

            // Check Interactive Viewport Minimap click-and-drag on the active page thumbnail
            int activeIdx = app.GetActivePageIndex();
            if (!isShift && !isCtrl && clickedIdx == activeIdx) {
                RECT minimapRc;
                bool isPartial = false;
                if (ComputeActiveMinimapRect(app, activeIdx, items[activeIdx], g_scrollY, minimapRc, isPartial) && isPartial) {
                    RECT hitRc = minimapRc;
                    InflateRect(&hitRc, 4, 4);
                    POINT pt = { x, y };
                    if (PtInRect(&hitRc, pt)) {
                        g_isMinimapDragging = true;
                        g_minimapPageIdx = activeIdx;
                        g_minimapOffsetX = x - minimapRc.left;
                        g_minimapOffsetY = y - minimapRc.top;
                        SetCapture(hWnd);
                        SetCursor(LoadCursor(NULL, IDC_SIZEALL));
                        return 0;
                    }
                }
            }

            g_dragSrc = clickedIdx;
            g_dragStartPt = { x, y };

            if (isShift) {
                app.SelectPageRange(clickedIdx);
                g_pendingSingleSelect = false;
                app.GoToPage(clickedIdx + 1);
            } else if (isCtrl) {
                app.SelectPageToggle(clickedIdx);
                g_pendingSingleSelect = false;
                app.GoToPage(clickedIdx + 1);
            } else {
                if (app.IsPageSelected(clickedIdx)) {
                    g_pendingSingleSelect = true;
                } else {
                    app.SelectPageSingle(clickedIdx);
                    g_pendingSingleSelect = false;
                    app.GoToPage(clickedIdx + 1);
                }
            }
            InvalidateRect(hWnd, NULL, FALSE);
        }
        return 0;
    }

    case WM_MOUSEMOVE: {
        int x = (short)LOWORD(lParam);
        int y = (short)HIWORD(lParam);

        if (g_isResizingSidebar && (wParam & MK_LBUTTON)) {
            POINT ptScreen = { x, y };
            ClientToScreen(hWnd, &ptScreen);
            int newW = g_resizeStartW + (ptScreen.x - g_resizeStartX);
            app.SetSidebarWidth(newW);
            InvalidateRect(hWnd, NULL, FALSE);
            UpdateWindow(hWnd);
            return 0;
        }

        if (g_isMinimapDragging && (wParam & MK_LBUTTON)) {
            RECT rcClient;
            GetClientRect(hWnd, &rcClient);
            int clientW = rcClient.right - rcClient.left;
            std::vector<SidebarItemLayout> items;
            int totalH = 0;
            ComputeSidebarLayout(app, clientW, items, totalH);

            if (g_minimapPageIdx >= 0 && g_minimapPageIdx < (int)items.size()) {
                const auto& item = items[g_minimapPageIdx];
                const auto& canvasPages = app.GetPages();
                HWND hCanvas = app.GetCanvasWindow();
                if (hCanvas && g_minimapPageIdx < (int)canvasPages.size()) {
                    const PageInfo& p = canvasPages[g_minimapPageIdx];
                    int curSX = 0, curSY = 0, canvasW = 0, canvasH = 0;
                    ContinuousCanvas::GetViewportInfo(hCanvas, curSX, curSY, canvasW, canvasH);
                    if (canvasW > 0 && canvasH > 0 && p.displayW > 0 && p.displayH > 0) {
                        int paperLeft = item.thumbX;
                        int paperTop = item.itemTop - g_scrollY;

                        double visWFrac = std::min(1.0, (double)canvasW / (double)p.displayW);
                        double visHFrac = std::min(1.0, (double)canvasH / (double)p.displayH);

                        double newLeftFrac = (double)((x - g_minimapOffsetX) - paperLeft) / (double)item.thumbW;
                        double newTopFrac = (double)((y - g_minimapOffsetY) - paperTop) / (double)item.thumbH;
                        newLeftFrac = std::clamp(newLeftFrac, 0.0, std::max(0.0, 1.0 - visWFrac));
                        newTopFrac = std::clamp(newTopFrac, 0.0, std::max(0.0, 1.0 - visHFrac));

                        int maxDispW = app.GetMaxDisplayWidth();
                        int totalW = maxDispW + 40;
                        int pageDocLeft = (totalW <= canvasW)
                            ? std::max(20, (canvasW - p.displayW) / 2)
                            : (20 + (maxDispW - p.displayW) / 2);

                        int newScrollX = (totalW <= canvasW) ? 0 : (pageDocLeft + (int)std::round(newLeftFrac * p.displayW));
                        int newScrollY = p.layoutTop + (int)std::round(newTopFrac * p.displayH);
                        ContinuousCanvas::SetScroll(hCanvas, newScrollX, newScrollY);
                    }
                }
            }
            return 0;
        }

        if (wParam & MK_LBUTTON) {
            if (!g_isDragging && g_dragSrc >= 0) {
                int dx = x - g_dragStartPt.x;
                int dy = y - g_dragStartPt.y;
                if (dx * dx + dy * dy > 25) {
                    g_isDragging = true;
                    g_isDragInside = true;
                    g_pendingSingleSelect = false;
                    SetCapture(hWnd);
                }
            }

            if (g_isDragging) {
                RECT rcClient;
                GetClientRect(hWnd, &rcClient);
                int clientW = rcClient.right - rcClient.left;
                POINT pt = { x, y };

                if (PtInRect(&rcClient, pt)) {
                    g_isDragInside = true;
                    SetCursor(LoadCursor(NULL, IDC_ARROW));

                    std::vector<SidebarItemLayout> items;
                    int totalH = 0;
                    ComputeSidebarLayout(app, clientW, items, totalH);
                    int hoverY = std::max(0, y + g_scrollY);
                    g_dragDest = HitTestDragDest(items, hoverY);

                    const int SCROLL_MARGIN = 35;
                    const int SCROLL_STEP = 10;

                    if (y < SCROLL_MARGIN) {
                        StartAutoScroll(hWnd, -SCROLL_STEP);
                    } else if (y > rcClient.bottom - SCROLL_MARGIN) {
                        StartAutoScroll(hWnd, SCROLL_STEP);
                    } else {
                        StopAutoScroll(hWnd);
                    }
                } else {
                    g_isDragInside = false;
                    SetCursor(LoadCursor(NULL, IDC_NO));
                    StopAutoScroll(hWnd);
                }
                InvalidateRect(hWnd, NULL, FALSE);
            }
        } else {
            if (!g_isHoverTracking) {
                TRACKMOUSEEVENT tme = { sizeof(TRACKMOUSEEVENT), TME_LEAVE, hWnd, 0 };
                if (TrackMouseEvent(&tme)) {
                    g_isHoverTracking = true;
                }
            }
            RECT rcClient;
            GetClientRect(hWnd, &rcClient);
            int clientW = rcClient.right - rcClient.left;
            std::vector<SidebarItemLayout> items;
            int totalH = 0;
            ComputeSidebarLayout(app, clientW, items, totalH);
            int candidate = HitTestSidebarPage(items, y + g_scrollY);
            if (candidate >= 0 && candidate < (int)items.size()) {
                int left = items[candidate].thumbX - 8;
                int right = items[candidate].thumbX + items[candidate].thumbW + 8;
                if (x < left || x >= right) {
                    candidate = -1;
                }
            }
            if (candidate != g_hoveredPageIdx) {
                g_hoveredPageIdx = candidate;
                InvalidateRect(hWnd, NULL, FALSE);
            }
        }
        return 0;
    }

    case WM_MOUSELEAVE: {
        g_isHoverTracking = false;
        if (g_hoveredPageIdx != -1) {
            g_hoveredPageIdx = -1;
            InvalidateRect(hWnd, NULL, FALSE);
        }
        return 0;
    }

    case WM_LBUTTONUP: {
        if (g_isResizingSidebar) {
            g_isResizingSidebar = false;
            if (GetCapture() == hWnd) ReleaseCapture();
            SetCursor(LoadCursor(NULL, IDC_ARROW));
            NavigationSidebar::ClearCache();
            InvalidateRect(hWnd, NULL, FALSE);
            UpdateWindow(hWnd);
            return 0;
        }
        if (g_isMinimapDragging) {
            ReleaseCapture();
            g_isMinimapDragging = false;
            g_minimapPageIdx = -1;
            SetCursor(LoadCursor(NULL, IDC_ARROW));
            InvalidateRect(hWnd, NULL, FALSE);
            return 0;
        }
        if (g_isDragging) {
            ReleaseCapture();
            StopAutoScroll(hWnd);

            RECT rcClient;
            GetClientRect(hWnd, &rcClient);
            POINT pt = { (short)LOWORD(lParam), (short)HIWORD(lParam) };

            if (PtInRect(&rcClient, pt) && g_isDragInside) {
                if (g_dragDest >= 0) {
                    app.MoveSelectedPages(g_dragDest);
                }
            }

            g_isDragging = false;
            g_isDragInside = false;
            g_dragSrc = -1;
            g_dragDest = -1;
            g_pendingSingleSelect = false;
            SetCursor(LoadCursor(NULL, IDC_ARROW));
            InvalidateRect(hWnd, NULL, FALSE);
        } else if (g_pendingSingleSelect && g_dragSrc >= 0) {
            app.SelectPageSingle(g_dragSrc);
            app.GoToPage(g_dragSrc + 1);
            g_pendingSingleSelect = false;
            g_dragSrc = -1;
            InvalidateRect(hWnd, NULL, FALSE);
        }
        return 0;
    }

    case WM_RBUTTONDOWN: {
        SetFocus(hWnd);
        int x = LOWORD(lParam);
        int y = HIWORD(lParam);
        RECT rcClient;
        GetClientRect(hWnd, &rcClient);
        int clientW = rcClient.right - rcClient.left;

        std::vector<SidebarItemLayout> items;
        int totalH = 0;
        ComputeSidebarLayout(app, clientW, items, totalH);
        int clickedIdx = HitTestSidebarPage(items, y + g_scrollY);
        int totalPages = (int)items.size();

        if (clickedIdx >= 0 && clickedIdx < totalPages) {
            if (!app.IsPageSelected(clickedIdx)) {
                app.SelectPageSingle(clickedIdx);
                app.GoToPage(clickedIdx + 1);
                InvalidateRect(hWnd, NULL, FALSE);
            }

            HMENU hMenu = CreatePopupMenu();
            int selCount = app.GetSelectedCount();
            std::wstring moveUpText = (selCount > 1) ? 
                (L"Move " + std::to_wstring(selCount) + L" pages up") :
                L"Move up";
            std::wstring moveDownText = (selCount > 1) ? 
                (L"Move " + std::to_wstring(selCount) + L" pages down") :
                L"Move down";

            AppendMenuW(hMenu, MF_STRING, 1011, L"Rotate Right");
            AppendMenuW(hMenu, MF_STRING, 1012, L"Rotate Left");
            AppendMenuW(hMenu, MF_STRING, 1003, L"Delete");
            AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
            AppendMenuW(hMenu, MF_STRING, 1013, L"Copy Page(s)\tCtrl+C");
            AppendMenuW(hMenu, app.HasCopiedPages() ? MF_STRING : (MF_STRING | MF_GRAYED), 1014, L"Paste Page(s)\tCtrl+V");
            AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
            AppendMenuW(hMenu, MF_STRING, 1006, moveUpText.c_str());
            AppendMenuW(hMenu, MF_STRING, 1007, moveDownText.c_str());
            AppendMenuW(hMenu, MF_STRING, 1008, L"Move to position");
            AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
            AppendMenuW(hMenu, MF_STRING, 1009, L"Insert PDF Files After This Page");
            AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
            AppendMenuW(hMenu, MF_STRING, 1010, L"Export as PDF");
            AppendMenuW(hMenu, MF_STRING, 1001, L"Export as JPG");
            AppendMenuW(hMenu, MF_STRING, 1002, L"New Page");

            POINT pt = { x, y };
            ClientToScreen(hWnd, &pt);

            PDFApp::ApplyUxThemeDarkMode(app.GetMainWindow(), app.IsDarkMode());
            PDFApp::ApplyUxThemeDarkMode(hWnd, app.IsDarkMode());

            int cmd = TrackPopupMenu(hMenu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hWnd, NULL);
            DestroyMenu(hMenu);

            if (cmd == 1011) {
                app.RotateSelectedPages(1);
            } else if (cmd == 1012) {
                app.RotateSelectedPages(-1);
            } else if (cmd == 1013) {
                app.CopySelectedPages();
            } else if (cmd == 1014) {
                app.PastePages();
            } else if (cmd == 1006) {
                app.MoveSelectedPagesUp();
            } else if (cmd == 1007) {
                app.MoveSelectedPagesDown();
            } else if (cmd == 1008) {
                if (!app.GetSelectedPages().empty()) {
                    int firstSel = *app.GetSelectedPages().begin();
                    int targetPage = firstSel + 1;
                    if (ShowMoveToPositionDialog(app.GetMainWindow(), totalPages, targetPage, targetPage)) {
                        int K = (int)app.GetSelectedPages().size();
                        int F = *app.GetSelectedPages().begin();
                        int destIndex = 0;
                        if (targetPage <= F + 1) {
                            destIndex = targetPage - 1;
                        } else {
                            int unselectedBefore = std::min(targetPage - 1, totalPages - K);
                            destIndex = unselectedBefore + K;
                        }
                        app.MoveSelectedPages(destIndex);
                    }
                }
            } else if (cmd == 1009) {
                app.AppendPdfFiles();
            } else if (cmd == 1004) {
                app.Undo();
            } else if (cmd == 1005) {
                app.Redo();
            } else if (cmd == 1010) {
                app.ExportSelectedPagesToPdf();
            } else if (cmd == 1001) {
                app.ExportSelectedPagesToJpg();
            } else if (cmd == 1002) {
                app.AddBlankPage(clickedIdx + 1);
            } else if (cmd == 1003) {
                app.DeleteSelectedPages();
            }
        }
        return 0;
    }

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hWnd, &ps);
        RECT clientRc;
        GetClientRect(hWnd, &clientRc);
        int clientW = clientRc.right - clientRc.left;
        int clientH = clientRc.bottom - clientRc.top;

        // Double buffering
        HDC memDC = CreateCompatibleDC(hdc);
        HBITMAP memBmp = CreateCompatibleBitmap(hdc, clientW, clientH);
        HBITMAP oldBmp = (HBITMAP)SelectObject(memDC, memBmp);

        bool isDark = app.IsDarkMode();

        // Sidebar background
        COLORREF sbBg = isDark ? RGB(24, 24, 27) : RGB(248, 249, 250);
        COLORREF sbBorder = isDark ? RGB(39, 39, 42) : RGB(225, 228, 232);

        HBRUSH hBg = CreateSolidBrush(sbBg);
        FillRect(memDC, &clientRc, hBg);
        DeleteObject(hBg);

        // Right separator border
        HPEN hSepPen = CreatePen(PS_SOLID, 1, sbBorder);
        HPEN hOldPen = (HPEN)SelectObject(memDC, hSepPen);
        MoveToEx(memDC, clientW - 1, 0, NULL);
        LineTo(memDC, clientW - 1, clientH);
        SelectObject(memDC, hOldPen);
        DeleteObject(hSepPen);

        int totalPages = app.GetPageCount();
        if (totalPages == 0) {
            // Draw empty hint
            SelectObject(memDC, g_hSidebarFont);
            SetTextColor(memDC, isDark ? RGB(161, 161, 170) : RGB(140, 145, 155));
            SetBkMode(memDC, TRANSPARENT);
            RECT textRc = { 10, 50, clientW - 10, 150 };
            DrawTextW(memDC, L"No PDF document available.\nPlease open a file to view the page list.", -1, &textRc, DT_CENTER | DT_WORDBREAK);
        } else {
            std::vector<SidebarItemLayout> items;
            int totalH = 0;
            ComputeSidebarLayout(app, clientW, items, totalH);
            int activeIdx = app.GetActivePageIndex();

            for (int i = 0; i < (int)items.size(); ++i) {
                const auto& lay = items[i];
                int itemTop = lay.itemTop - g_scrollY;
                int itemBottom = itemTop + lay.slotHeight;

                if (itemBottom < -20) continue;
                if (itemTop > clientH + 20) break;

                int thumbX = lay.thumbX;
                int thumbW = lay.thumbW;
                int thumbH = lay.thumbH;
                bool isSelected = app.IsPageSelected(i);
                bool isHovered = (!isSelected && i == g_hoveredPageIdx);

                // Card background & selection/hover highlight (borderless, no outer stroke)
                RECT cardRc = { thumbX - 8, itemTop - 4, thumbX + thumbW + 8, itemTop + thumbH + 28 };
                if (isSelected) {
                    COLORREF selBg = isDark ? RGB(29, 78, 216) : RGB(219, 234, 254);         // #1D4ED8 (Dark) / #DBEAFE (Light)
                    HBRUSH hSelBg = CreateSolidBrush(selBg);
                    FillRect(memDC, &cardRc, hSelBg);
                    DeleteObject(hSelBg);
                } else if (isHovered) {
                    COLORREF hoverBg = isDark ? RGB(39, 39, 42) : RGB(228, 228, 231);       // #27272A (Dark) / #E4E4E7 (Light)
                    HBRUSH hHoverBg = CreateSolidBrush(hoverBg);
                    FillRect(memDC, &cardRc, hHoverBg);
                    DeleteObject(hHoverBg);
                }

                // Thumbnail page background (white paper with subtle drop shadow matching true aspect ratio)
                RECT shadowRc = { thumbX + 2, itemTop + 2, thumbX + thumbW + 2, itemTop + thumbH + 2 };
                COLORREF shadowCol = isDark ? RGB(8, 8, 10) : RGB(220, 224, 230);
                HBRUSH hShadow = CreateSolidBrush(shadowCol);
                FillRect(memDC, &shadowRc, hShadow);
                DeleteObject(hShadow);

                RECT paperRc = { thumbX, itemTop, thumbX + thumbW, itemTop + thumbH };
                HBRUSH hWhite = CreateSolidBrush(RGB(255, 255, 255));
                FillRect(memDC, &paperRc, hWhite);
                DeleteObject(hWhite);

                // Draw thumbnail content using dedicated thumbnail cache
                // During live resize drag: keep existing cached resolution and stretch smoothly;
                // once drag finishes: cache is cleared and re-rendered at exact target resolution.
                HBITMAP hThumbBmp = NULL;
                BITMAP cachedBm = { 0 };
                auto it = g_thumbCache.find(i);
                if (it != g_thumbCache.end() && it->second && GetObject(it->second, sizeof(BITMAP), &cachedBm)) {
                    if (g_isResizingSidebar || (cachedBm.bmWidth == thumbW && cachedBm.bmHeight == thumbH)) {
                        hThumbBmp = it->second;
                    } else {
                        DeleteObject(it->second);
                        g_thumbCache.erase(it);
                    }
                }
                if (!hThumbBmp) {
                    HDC thumbMemDC = CreateCompatibleDC(hdc);
                    hThumbBmp = CreateCompatibleBitmap(hdc, thumbW, thumbH);
                    HBITMAP oldThumbBmp = (HBITMAP)SelectObject(thumbMemDC, hThumbBmp);

                    RECT cleanThumbRc = { 0, 0, thumbW, thumbH };
                    FillRect(thumbMemDC, &cleanThumbRc, (HBRUSH)GetStockObject(WHITE_BRUSH));

                    app.RenderThumbnailToDC(thumbMemDC, i, 0, 0, thumbW, thumbH);

                    SelectObject(thumbMemDC, oldThumbBmp);
                    DeleteDC(thumbMemDC);
                    g_thumbCache[i] = hThumbBmp;
                    GetObject(hThumbBmp, sizeof(BITMAP), &cachedBm);
                }

                if (hThumbBmp) {
                    HDC bmpDC = CreateCompatibleDC(hdc);
                    HBITMAP oldB = (HBITMAP)SelectObject(bmpDC, hThumbBmp);
                    if (cachedBm.bmWidth == thumbW && cachedBm.bmHeight == thumbH) {
                        BitBlt(memDC, thumbX, itemTop, thumbW, thumbH, bmpDC, 0, 0, SRCCOPY);
                    } else {
                        int oldMode = SetStretchBltMode(memDC, HALFTONE);
                        SetBrushOrgEx(memDC, 0, 0, NULL);
                        StretchBlt(memDC, thumbX, itemTop, thumbW, thumbH, bmpDC, 0, 0, cachedBm.bmWidth, cachedBm.bmHeight, SRCCOPY);
                        SetStretchBltMode(memDC, oldMode);
                    }
                    SelectObject(bmpDC, oldB);
                    DeleteDC(bmpDC);
                }

                // Page outline border (neutral paper edge, no blue selection border)
                COLORREF borderCol = isDark ? RGB(63, 63, 70) : RGB(200, 205, 212);
                HPEN hPaperPen = CreatePen(PS_SOLID, 1, borderCol);
                HPEN hOldP = (HPEN)SelectObject(memDC, hPaperPen);
                HBRUSH hNullBr = (HBRUSH)GetStockObject(NULL_BRUSH);
                HBRUSH hOldBr = (HBRUSH)SelectObject(memDC, hNullBr);
                Rectangle(memDC, paperRc.left, paperRc.top, paperRc.right, paperRc.bottom);
                SelectObject(memDC, hOldBr);
                SelectObject(memDC, hOldP);
                DeleteObject(hPaperPen);

                // Interactive Viewport Minimap: dim regions outside visible viewport + 2px red outline (#E11D48)
                if (i == activeIdx) {
                    RECT minimapRc;
                    bool isPartial = false;
                    if (ComputeActiveMinimapRect(app, i, lay, g_scrollY, minimapRc, isPartial)) {
                        int mx1 = std::max(paperRc.left, minimapRc.left);
                        int my1 = std::max(paperRc.top, minimapRc.top);
                        int mx2 = std::min(paperRc.right, minimapRc.right);
                        int my2 = std::min(paperRc.bottom, minimapRc.bottom);

                        if (isPartial) {
                            Gdiplus::Graphics gDim(memDC);
                            Gdiplus::SolidBrush dimBrush(Gdiplus::Color(120, 0, 0, 0));
                            // Top strip
                            if (my1 > paperRc.top) {
                                gDim.FillRectangle(&dimBrush, (INT)paperRc.left, (INT)paperRc.top,
                                    (INT)(paperRc.right - paperRc.left), (INT)(my1 - paperRc.top));
                            }
                            // Bottom strip
                            if (paperRc.bottom > my2) {
                                gDim.FillRectangle(&dimBrush, (INT)paperRc.left, (INT)my2,
                                    (INT)(paperRc.right - paperRc.left), (INT)(paperRc.bottom - my2));
                            }
                            // Left strip
                            if (mx1 > paperRc.left && my2 > my1) {
                                gDim.FillRectangle(&dimBrush, (INT)paperRc.left, (INT)my1,
                                    (INT)(mx1 - paperRc.left), (INT)(my2 - my1));
                            }
                            // Right strip
                            if (paperRc.right > mx2 && my2 > my1) {
                                gDim.FillRectangle(&dimBrush, (INT)mx2, (INT)my1,
                                    (INT)(paperRc.right - mx2), (INT)(my2 - my1));
                            }
                        }

                        HPEN hMiniPen = CreatePen(PS_SOLID, 2, RGB(225, 29, 72)); // #E11D48
                        HPEN hOldMiniPen = (HPEN)SelectObject(memDC, hMiniPen);
                        HBRUSH hOldMiniBr = (HBRUSH)SelectObject(memDC, GetStockObject(NULL_BRUSH));
                        Rectangle(memDC, mx1, my1, mx2, my2);
                        SelectObject(memDC, hOldMiniBr);
                        SelectObject(memDC, hOldMiniPen);
                        DeleteObject(hMiniPen);
                    }
                }

                // Page number text below thumbnail
                SelectObject(memDC, isSelected ? g_hSidebarBoldFont : g_hSidebarFont);
                COLORREF textCol;
                if (isSelected) {
                    textCol = isDark ? RGB(255, 255, 255) : RGB(30, 58, 138);
                } else {
                    textCol = isDark ? RGB(212, 212, 216) : RGB(60, 64, 67);
                }
                SetTextColor(memDC, textCol);
                SetBkMode(memDC, TRANSPARENT);
                RECT labelRc = { thumbX - 8, itemTop + thumbH + 5, thumbX + thumbW + 8, itemTop + thumbH + 25 };
                std::wstring label = L"Page " + std::to_wstring(i + 1);
                DrawTextW(memDC, label.c_str(), -1, &labelRc, DT_CENTER | DT_SINGLELINE);
            }

            // Draw drag destination insertion indicator line and floating count badge
            if (g_isDragging && g_isDragInside && g_dragDest >= 0) {
                int lineY = 10 - g_scrollY - 3;
                if (g_dragDest < (int)items.size()) {
                    lineY = items[g_dragDest].itemTop - g_scrollY - 6;
                } else if (!items.empty()) {
                    const auto& last = items.back();
                    lineY = last.itemTop + last.slotHeight - g_scrollY - 4;
                }
                HPEN hDragPen = CreatePen(PS_SOLID, 3, RGB(26, 115, 232)); // Google / Windows primary blue
                HPEN hOldP = (HPEN)SelectObject(memDC, hDragPen);
                MoveToEx(memDC, 10, lineY, NULL);
                LineTo(memDC, clientW - 10, lineY);
                SelectObject(memDC, hOldP);
                DeleteObject(hDragPen);

                // Draw drag badge
                int selCount = app.GetSelectedCount();
                std::wstring badgeText = (selCount > 1) ? 
                    (L"📦 Move " + std::to_wstring(selCount) + L" pages") : 
                    L"📄 Move 1 page";
                
                SelectObject(memDC, g_hSidebarBoldFont);
                SIZE sz;
                GetTextExtentPoint32W(memDC, badgeText.c_str(), (int)badgeText.size(), &sz);

                int badgeW = sz.cx + 20;
                int badgeH = sz.cy + 10;
                int badgeX = (clientW - badgeW) / 2;
                int badgeY = lineY - badgeH - 4;
                if (badgeY < 5) badgeY = lineY + 6;

                RECT bRc = { badgeX, badgeY, badgeX + badgeW, badgeY + badgeH };
                HBRUSH hBadgeBr = CreateSolidBrush(RGB(32, 33, 36)); // Dark sleek badge
                HPEN hBadgePen = CreatePen(PS_SOLID, 1, RGB(95, 99, 104));
                HPEN hOldBadgePen = (HPEN)SelectObject(memDC, hBadgePen);
                HBRUSH hOldBadgeBr = (HBRUSH)SelectObject(memDC, hBadgeBr);
                RoundRect(memDC, bRc.left, bRc.top, bRc.right, bRc.bottom, 6, 6);
                SelectObject(memDC, hOldBadgeBr);
                SelectObject(memDC, hOldBadgePen);
                DeleteObject(hBadgePen);
                DeleteObject(hBadgeBr);

                SetTextColor(memDC, RGB(255, 255, 255));
                SetBkMode(memDC, TRANSPARENT);
                DrawTextW(memDC, badgeText.c_str(), -1, &bRc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            }
        }

        BitBlt(hdc, 0, 0, clientW, clientH, memDC, 0, 0, SRCCOPY);
        SelectObject(memDC, oldBmp);
        DeleteObject(memBmp);
        DeleteDC(memDC);

        EndPaint(hWnd, &ps);
        return 0;
    }
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

bool NavigationSidebar::RegisterClass(HINSTANCE hInstance) {
    WNDCLASSEXW wc = { sizeof(WNDCLASSEXW) };
    wc.lpfnWndProc = SidebarWndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = L"FeathrPDFNavigationSidebarClass";
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = NULL;
    return RegisterClassExW(&wc) != 0;
}

HWND NavigationSidebar::Create(HWND hWndParent, HINSTANCE hInstance) {
    return CreateWindowExW(
        0, L"FeathrPDFNavigationSidebarClass", L"",
        WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_VSCROLL,
        0, 88, 220, 600,
        hWndParent, NULL, hInstance, NULL
    );
}
