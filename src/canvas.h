#pragma once

#include <windows.h>
#include <d2d1.h>

class ContinuousCanvas {
public:
    static bool RegisterClass(HINSTANCE hInstance);
    static HWND Create(HWND hWndParent, HINSTANCE hInstance);
    static void UpdateScroll(HWND hCanvas);
    static void ScrollToPage(HWND hCanvas, int pageIdx);
    static void ScrollToPageTop(HWND hCanvas, int pageIdx);
    static void ScrollToPageBottom(HWND hCanvas, int pageIdx);
    static void ScrollByDelta(HWND hCanvas, int deltaX, int deltaY);
    static void ResetScroll();
    static void ApplyZoomWithAnchor(HWND hCanvas, float oldZoom, float newZoom, int anchorX = -1, int anchorY = -1);
    static int GetScrollY();
    static int GetScrollX();
    static void SetScroll(HWND hCanvas, int scrollX, int scrollY);
    // Applies a scroll offset WITHOUT repainting. Used for silent session restore so the
    // very first viewport frame is already drawn at the resumed position (no visual jump).
    static void RestoreScroll(HWND hCanvas, int scrollX, int scrollY);
    static void GetViewportInfo(HWND hCanvas, int& scrollX, int& scrollY, int& clientW, int& clientH);
    static ID2D1HwndRenderTarget* GetRenderTarget();
    static bool HasTextSelection();
    static bool CopyTextSelection(HWND hCanvas);
    static bool HasImageSelection();
    static bool CopyImageSelection(HWND hCanvas);
    static void ClearTextSelection(HWND hCanvas);
    static void SetFileDragHover(HWND hCanvas, bool hover);
};
