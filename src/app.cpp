#include "app.h"
#include "ribbon.h"
#include "sidebar.h"
#include "canvas.h"
#include "printer.h"
#include "history.h"
#include "resource.h"
#include <shlobj.h>
#include <shellapi.h>
#include <uxtheme.h>
#include <dwmapi.h>
#include <chrono>
#include <ctime>
#include <sstream>
#include <iomanip>
#include <functional>

static int GetEncoderClsid(const WCHAR* format, CLSID* pClsid) {
    UINT num = 0, size = 0;
    Gdiplus::GetImageEncodersSize(&num, &size);
    if (size == 0) return -1;
    Gdiplus::ImageCodecInfo* pImageCodecInfo = (Gdiplus::ImageCodecInfo*)(malloc(size));
    if (!pImageCodecInfo) return -1;
    Gdiplus::GetImageEncoders(num, size, pImageCodecInfo);
    for (UINT j = 0; j < num; ++j) {
        if (wcscmp(pImageCodecInfo[j].MimeType, format) == 0) {
            *pClsid = pImageCodecInfo[j].Clsid;
            free(pImageCodecInfo);
            return j;
        }
    }
    free(pImageCodecInfo);
    return -1;
}

struct StreamingFileWriter : FPDF_FILEWRITE {
    HANDLE hFile;
};

static int WriteBlock(FPDF_FILEWRITE* pThis, const void* pData, unsigned long size) {
    if (!pThis || !pData || size == 0) return 1;
    StreamingFileWriter* writer = static_cast<StreamingFileWriter*>(pThis);
    DWORD written = 0;
    if (WriteFile(writer->hFile, pData, size, &written, NULL)) {
        return (written == size);
    }
    return 0;
}

static bool SaveDocToFileDirect(FPDF_DOCUMENT doc, const std::wstring& path) {
    if (!doc) return false;
    HANDLE hFile = CreateFileW(path.c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    StreamingFileWriter writer;
    writer.version = 1;
    writer.WriteBlock = WriteBlock;
    writer.hFile = hFile;

    FPDF_BOOL ok = FPDF_SaveAsCopy(doc, &writer, 0);
    CloseHandle(hFile);
    return (ok != 0);
}

static void VisualPtToPdfUserSpace(FPDF_PAGE p, double ptW, double ptH, float vx, float vy, float& outX, float& outY) {
    int vScaleW = std::max(1, (int)std::round(ptW * 100.0));
    int vScaleH = std::max(1, (int)std::round(ptH * 100.0));
    int devX = (int)std::round((double)vx * 100.0);
    int devY = (int)std::round((ptH - (double)vy) * 100.0);
    double px = vx, py = vy;
    if (FPDF_DeviceToPage(p, 0, 0, vScaleW, vScaleH, 0, devX, devY, &px, &py)) {
        outX = (float)px;
        outY = (float)py;
    } else {
        outX = vx;
        outY = vy;
    }
}

static void PdfUserSpaceToVisualPt(FPDF_PAGE p, double ptW, double ptH, float px, float py, float& outVx, float& outVy) {
    int vScaleW = std::max(1, (int)std::round(ptW * 100.0));
    int vScaleH = std::max(1, (int)std::round(ptH * 100.0));
    int devX = 0, devY = 0;
    if (FPDF_PageToDevice(p, 0, 0, vScaleW, vScaleH, 0, (double)px, (double)py, &devX, &devY)) {
        outVx = (float)((double)devX / 100.0);
        outVy = (float)(ptH - (double)devY / 100.0);
    } else {
        outVx = px;
        outVy = py;
    }
}

static void LoadHighlightAnnotationsFromPage(FPDF_DOCUMENT doc, int pageIdx, PageItem& item, int& nextAnnotId) {
    if (!doc || pageIdx < 0) return;
    FPDF_PAGE p = FPDF_LoadPage(doc, pageIdx);
    if (!p) return;

    int annotCount = FPDFPage_GetAnnotCount(p);
    if (annotCount <= 0) {
        FPDF_ClosePage(p);
        return;
    }

    double ptW = FPDF_GetPageWidthF(p);
    double ptH = FPDF_GetPageHeightF(p);
    if (ptW <= 0.0) ptW = item.widthPt;
    if (ptH <= 0.0) ptH = item.heightPt;

    std::vector<AnnotationItem> loaded;
    for (int idx = annotCount - 1; idx >= 0; --idx) {
        FPDF_ANNOTATION annot = FPDFPage_GetAnnot(p, idx);
        if (!annot) continue;

        if (FPDFAnnot_GetSubtype(annot) == FPDF_ANNOT_HIGHLIGHT) {
            int flags = FPDFAnnot_GetFlags(annot);
            if ((flags & FPDF_ANNOT_FLAG_HIDDEN) || (flags & FPDF_ANNOT_FLAG_NOVIEW)) {
                FPDFPage_CloseAnnot(annot);
                continue;
            }

            unsigned int r = 255, g = 235, b = 59, a = 102;
            if (!FPDFAnnot_GetColor(annot, FPDFANNOT_COLORTYPE_Color, &r, &g, &b, &a)) {
                int objCount = FPDFAnnot_GetObjectCount(annot);
                for (int oi = 0; oi < objCount; ++oi) {
                    FPDF_PAGEOBJECT obj = FPDFAnnot_GetObject(annot, oi);
                    if (obj && FPDFPageObj_GetFillColor(obj, &r, &g, &b, &a)) {
                        break;
                    }
                }
            }
            if (a == 0) a = 102;

            AnnotationItem itemAnnot;
            itemAnnot.id = ++nextAnnotId;
            itemAnnot.type = ANNOT_HIGHLIGHT;
            itemAnnot.color = RGB((BYTE)r, (BYTE)g, (BYTE)b);
            itemAnnot.opacity = std::clamp((float)a / 255.0f, 0.1f, 1.0f);
            itemAnnot.is_active = true;

            auto addPdfBox = [&](float px1, float py1, float px2, float py2) {
                float vx1, vy1, vx2, vy2;
                PdfUserSpaceToVisualPt(p, ptW, ptH, px1, py1, vx1, vy1);
                PdfUserSpaceToVisualPt(p, ptW, ptH, px2, py2, vx2, vy2);
                float left = std::min(vx1, vx2);
                float right = std::max(vx1, vx2);
                float bottom = std::min(vy1, vy2);
                float top = std::max(vy1, vy2);
                if (right > left && top > bottom) {
                    itemAnnot.rects.push_back({ left, top, right, bottom });
                }
            };

            size_t qpCount = FPDFAnnot_CountAttachmentPoints(annot);
            for (size_t q = 0; q < qpCount; ++q) {
                FS_QUADPOINTSF quad = {};
                if (FPDFAnnot_GetAttachmentPoints(annot, q, &quad)) {
                    float px1 = std::min({ quad.x1, quad.x2, quad.x3, quad.x4 });
                    float px2 = std::max({ quad.x1, quad.x2, quad.x3, quad.x4 });
                    float py1 = std::min({ quad.y1, quad.y2, quad.y3, quad.y4 });
                    float py2 = std::max({ quad.y1, quad.y2, quad.y3, quad.y4 });
                    addPdfBox(px1, py1, px2, py2);
                }
            }

            if (itemAnnot.rects.empty()) {
                FS_RECTF rect = {};
                if (FPDFAnnot_GetRect(annot, &rect)) {
                    addPdfBox(rect.left, rect.bottom, rect.right, rect.top);
                }
            }

            FPDFPage_CloseAnnot(annot);

            if (!itemAnnot.rects.empty()) {
                itemAnnot.rectX1 = itemAnnot.rects[0].left;
                itemAnnot.rectY1 = itemAnnot.rects[0].bottom;
                itemAnnot.rectX2 = itemAnnot.rects[0].right;
                itemAnnot.rectY2 = itemAnnot.rects[0].top;
                for (const auto& rc : itemAnnot.rects) {
                    itemAnnot.rectX1 = std::min(itemAnnot.rectX1, rc.left);
                    itemAnnot.rectY1 = std::min(itemAnnot.rectY1, rc.bottom);
                    itemAnnot.rectX2 = std::max(itemAnnot.rectX2, rc.right);
                    itemAnnot.rectY2 = std::max(itemAnnot.rectY2, rc.top);
                }
                loaded.push_back(std::move(itemAnnot));
                // Remove from in-memory source page so it is rendered once via Multiply
                // and can be erased/undone/redone/saved cleanly.
                FPDFPage_RemoveAnnot(p, idx);
            }
        } else {
            FPDFPage_CloseAnnot(annot);
        }
    }

    for (auto it = loaded.rbegin(); it != loaded.rend(); ++it) {
        item.annotations.push_back(std::move(*it));
    }

    FPDF_ClosePage(p);
}

static void WriteAnnotationsToPdfPage(FPDF_PAGE p, const PageItem& item) {
    if (!p || item.annotations.empty()) {
        if (p && item.is_blank_page) FPDFPage_GenerateContent(p);
        return;
    }
    double ptW = FPDF_GetPageWidthF(p);
    double ptH = FPDF_GetPageHeightF(p);
    if (ptW <= 0.0) ptW = item.widthPt;
    if (ptH <= 0.0) ptH = item.heightPt;

    for (const auto& a : item.annotations) {
        if (!a.is_active) continue;
        int r = GetRValue(a.color);
        int gVal = GetGValue(a.color);
        int b = GetBValue(a.color);
        int alpha = std::clamp((int)(a.opacity * 255.0f), 10, 255);

        if (a.type == ANNOT_HIGHLIGHT) {
            std::vector<FS_RECTF> boxList = a.rects;
            if (boxList.empty()) {
                boxList.push_back({ a.rectX1, a.rectY1, a.rectX2, a.rectY2 });
            }
            float minX = 1e9f, minY = 1e9f, maxX = -1e9f, maxY = -1e9f;
            std::vector<FS_RECTF> pdfRects;
            pdfRects.reserve(boxList.size());
            for (const auto& rc : boxList) {
                float vx1 = std::min(rc.left, rc.right);
                float vx2 = std::max(rc.left, rc.right);
                float vy1 = std::min(rc.bottom, rc.top);
                float vy2 = std::max(rc.bottom, rc.top);
                float px1, py1, px2, py2;
                VisualPtToPdfUserSpace(p, ptW, ptH, vx1, vy1, px1, py1);
                VisualPtToPdfUserSpace(p, ptW, ptH, vx2, vy2, px2, py2);
                float rx1 = std::min(px1, px2), rx2 = std::max(px1, px2);
                float ry1 = std::min(py1, py2), ry2 = std::max(py1, py2);
                minX = std::min(minX, rx1); minY = std::min(minY, ry1);
                maxX = std::max(maxX, rx2); maxY = std::max(maxY, ry2);
                pdfRects.push_back({ rx1, ry2, rx2, ry1 });
            }
            FPDF_ANNOTATION annot = FPDFPage_CreateAnnot(p, FPDF_ANNOT_HIGHLIGHT);
            if (annot && !pdfRects.empty()) {
                FS_RECTF outerRect = { minX, minY, maxX, maxY };
                FPDFAnnot_SetRect(annot, &outerRect);
                FPDFAnnot_SetColor(annot, FPDFANNOT_COLORTYPE_Color, r, gVal, b, alpha);
                for (const auto& pr : pdfRects) {
                    FS_QUADPOINTSF quad = { pr.left, pr.top, pr.right, pr.top, pr.left, pr.bottom, pr.right, pr.bottom };
                    FPDFAnnot_AppendAttachmentPoints(annot, &quad);
                }
                FPDFAnnot_SetFlags(annot, FPDF_ANNOT_FLAG_PRINT);
                FPDFPage_CloseAnnot(annot);
            } else if (annot) {
                FPDFPage_CloseAnnot(annot);
            }
        } else if (a.type == ANNOT_HIGHLIGHT_POLYGON && a.points.size() >= 3) {
            float sx0, sy0;
            VisualPtToPdfUserSpace(p, ptW, ptH, a.points[0].x, a.points[0].y, sx0, sy0);
            FPDF_PAGEOBJECT path = FPDFPageObj_CreateNewPath(sx0, sy0);
            if (path) {
                for (size_t k = 1; k < a.points.size(); ++k) {
                    float px, py;
                    VisualPtToPdfUserSpace(p, ptW, ptH, a.points[k].x, a.points[k].y, px, py);
                    FPDFPath_LineTo(path, px, py);
                }
                FPDFPath_Close(path);
                FPDFPageObj_SetFillColor(path, r, gVal, b, alpha);
                FPDFPath_SetDrawMode(path, FPDF_FILLMODE_WINDING, 0);
                FPDFPageObj_SetBlendMode(path, "Multiply");
                if (!FPDFPage_InsertObjectAtIndex(p, path, 0)) {
                    FPDFPage_InsertObject(p, path);
                }
            }
        } else if (a.type == ANNOT_INK && a.points.size() > 1) {
            float sx0, sy0;
            VisualPtToPdfUserSpace(p, ptW, ptH, a.points[0].x, a.points[0].y, sx0, sy0);
            FPDF_PAGEOBJECT path = FPDFPageObj_CreateNewPath(sx0, sy0);
            if (path) {
                for (size_t k = 1; k < a.points.size(); ++k) {
                    float px, py;
                    VisualPtToPdfUserSpace(p, ptW, ptH, a.points[k].x, a.points[k].y, px, py);
                    FPDFPath_LineTo(path, px, py);
                }
                FPDFPageObj_SetStrokeColor(path, r, gVal, b, alpha);
                FPDFPageObj_SetStrokeWidth(path, a.strokeWidth > 0 ? a.strokeWidth : 2.5f);
                FPDFPath_SetDrawMode(path, FPDF_FILLMODE_NONE, 1);
                FPDFPage_InsertObject(p, path);
            }
        }
    }
    FPDFPage_GenerateContent(p);
}

static void ApplyMultiplyHighlightsToPixelBuffer(BYTE* bgraBuf, int strideBytes,
    int tileX, int tileY, int tileW, int tileH, int fullW, int fullH, const PageItem& item) {
    if (!bgraBuf || tileW <= 0 || tileH <= 0 || fullW <= 0 || fullH <= 0) return;
    if (item.widthPt <= 0.0 || item.heightPt <= 0.0 || item.annotations.empty()) return;

    bool hasHighlights = false;
    for (const auto& a : item.annotations) {
        if (a.is_active && a.type == ANNOT_HIGHLIGHT) {
            hasHighlights = true;
            break;
        }
    }
    if (!hasHighlights) return;

    double scaleX = (double)fullW / item.widthPt;
    double scaleY = (double)fullH / item.heightPt;

    struct PixRect { int x1, y1, x2, y2; };
    std::vector<PixRect> pixRects;
    std::vector<std::pair<int, int>> spans;

    for (const auto& a : item.annotations) {
        if (!a.is_active || a.type != ANNOT_HIGHLIGHT) continue;

        float alpha = std::clamp(a.opacity, 0.1f, 1.0f);
        COLORREF c = (a.color != 0) ? a.color : RGB(255, 235, 59);
        int hlR = std::clamp((int)std::round(255.0f - (255.0f - (float)GetRValue(c)) * alpha), 0, 255);
        int hlG = std::clamp((int)std::round(255.0f - (255.0f - (float)GetGValue(c)) * alpha), 0, 255);
        int hlB = std::clamp((int)std::round(255.0f - (255.0f - (float)GetBValue(c)) * alpha), 0, 255);

        pixRects.clear();
        int minPy = tileH, maxPy = 0;

        auto pushRect = [&](float leftPt, float bottomPt, float rightPt, float topPt) {
            int fx1 = (int)std::floor(std::min(leftPt, rightPt) * scaleX);
            int fx2 = (int)std::ceil(std::max(leftPt, rightPt) * scaleX);
            int fy1 = (int)std::floor((item.heightPt - std::max(bottomPt, topPt)) * scaleY);
            int fy2 = (int)std::ceil((item.heightPt - std::min(bottomPt, topPt)) * scaleY);

            int rx1 = std::max(0, fx1 - tileX);
            int rx2 = std::min(tileW, fx2 - tileX);
            int ry1 = std::max(0, fy1 - tileY);
            int ry2 = std::min(tileH, fy2 - tileY);
            if (rx2 > rx1 && ry2 > ry1) {
                pixRects.push_back({ rx1, ry1, rx2, ry2 });
                minPy = std::min(minPy, ry1);
                maxPy = std::max(maxPy, ry2);
            }
        };

        if (!a.rects.empty()) {
            for (const auto& r : a.rects) {
                pushRect(r.left, r.bottom, r.right, r.top);
            }
        } else {
            pushRect(a.rectX1, a.rectY1, a.rectX2, a.rectY2);
        }

        if (pixRects.empty()) continue;

        for (int py = minPy; py < maxPy; ++py) {
            spans.clear();
            for (const auto& pr : pixRects) {
                if (py >= pr.y1 && py < pr.y2) {
                    spans.push_back({ pr.x1, pr.x2 });
                }
            }
            if (spans.empty()) continue;

            if (spans.size() > 1) {
                std::sort(spans.begin(), spans.end());
                size_t writeIdx = 0;
                for (size_t k = 1; k < spans.size(); ++k) {
                    if (spans[k].first <= spans[writeIdx].second) {
                        spans[writeIdx].second = std::max(spans[writeIdx].second, spans[k].second);
                    } else {
                        spans[++writeIdx] = spans[k];
                    }
                }
                spans.resize(writeIdx + 1);
            }

            BYTE* rowBase = bgraBuf + (size_t)py * strideBytes;
            for (const auto& sp : spans) {
                BYTE* px = rowBase + (size_t)sp.first * 4;
                for (int x = sp.first; x < sp.second; ++x, px += 4) {
                    px[0] = (BYTE)((px[0] * hlB) / 255);
                    px[1] = (BYTE)((px[1] * hlG) / 255);
                    px[2] = (BYTE)((px[2] * hlR) / 255);
                }
            }
        }
    }
}

static void EnsurePageRotation(FPDF_PAGE p, const PageItem& item) {
    if (!p) return;
    if (item.baseRotation < 0) {
        item.baseRotation = FPDFPage_GetRotation(p);
        if (item.baseRotation < 0) item.baseRotation = 0;
    }
    int targetRot = (item.baseRotation + item.rotationDelta + 4) % 4;
    if (FPDFPage_GetRotation(p) != targetRot) {
        FPDFPage_SetRotation(p, targetRot);
    }
}

PDFApp::PDFApp()
    : m_hInstance(NULL)
    , m_hWndMain(NULL)
    , m_hWndRibbon(NULL)
    , m_hWndSidebar(NULL)
    , m_hWndCanvas(NULL)
    , m_nextDocId(0)
    , m_nextPageId(0)
    , m_nextAnnotId(0)
    , m_anchorPageIndex(0)
    , m_activePageIndex(0)
    , m_zoom(1.0f)
    , m_tool(TOOL_PAN)
    , m_highlightEverywhere(false)
    , m_freeFormHighlight(false)
    , m_isDarkMode(false)
    , m_isModified(false)
    , m_sidebarVisible(true)
    , m_sidebarWidth(220)
    , m_ribbonCollapsed(false)
    , m_baseTotalHeight(0.0)
    , m_baseMaxDisplayWidth(0.0)
    , m_baseTotalWidth(0.0)
    , m_totalLayoutHeight(0)
    , m_totalLayoutWidth(0)
    , m_maxDisplayWidth(0)
    , m_isZooming(false)
    , m_pasteDocId(0)
    , m_gdiplusToken(0)
{
    m_penConfig = { RGB(220, 38, 38), 2.5f, 1.0f };
    m_highlightConfig = { RGB(255, 235, 59), 15.0f, 0.35f };
}

PDFApp::~PDFApp() {
    Shutdown();
}

bool PDFApp::Initialize(HINSTANCE hInstance, HWND hWndMain) {
    m_hInstance = hInstance;
    m_hWndMain = hWndMain;

    // Initialize GDI+
    Gdiplus::GdiplusStartupInput gdiplusStartupInput;
    Gdiplus::GdiplusStartup(&m_gdiplusToken, &gdiplusStartupInput, NULL);

    // Initialize PDFium
    FPDF_InitLibrary();

    // Load reading session history & preferences
    SessionHistory::Instance().Load();
    m_isDarkMode = SessionHistory::Instance().IsDarkMode();
    m_highlightEverywhere = SessionHistory::Instance().IsHighlightEverywhere();
    m_freeFormHighlight = SessionHistory::Instance().IsFreeFormHighlight();
    m_sidebarWidth = std::max(GetMinSidebarWidth(), SessionHistory::Instance().GetSidebarWidth());
    SetDarkMode(m_isDarkMode);

    UpdateTitleBar();
    return true;
}

void PDFApp::InvalidateBasePageCache(int pageIdx) {
    if (pageIdx == -1) {
        for (auto& pair : m_basePageCache) {
            if (pair.second.hBitmap) {
                DeleteObject(pair.second.hBitmap);
            }
        }
        m_basePageCache.clear();
    } else {
        auto it = m_basePageCache.find(pageIdx);
        if (it != m_basePageCache.end()) {
            if (it->second.hBitmap) {
                DeleteObject(it->second.hBitmap);
            }
            m_basePageCache.erase(it);
        }
    }
}

void PDFApp::InvalidateAnnotCache(int pageIdx) {
    if (pageIdx == -1) {
        for (auto& pair : m_annotOverlayCache) {
            if (pair.second.hBitmap) {
                DeleteObject(pair.second.hBitmap);
            }
        }
        m_annotOverlayCache.clear();
    } else {
        auto it = m_annotOverlayCache.find(pageIdx);
        if (it != m_annotOverlayCache.end()) {
            if (it->second.hBitmap) {
                DeleteObject(it->second.hBitmap);
            }
            m_annotOverlayCache.erase(it);
        }
    }
}

void PDFApp::InvalidateD2DCache(int pageIdx) {
    if (pageIdx == -1) {
        for (auto& pair : m_d2dPageCache) {
            if (pair.second.pBitmap) {
                pair.second.pBitmap->Release();
            }
        }
        m_d2dPageCache.clear();
        for (auto& pair : m_d2dTileCache) {
            if (pair.second.pBitmap) {
                pair.second.pBitmap->Release();
            }
        }
        m_d2dTileCache.clear();
    } else {
        auto it = m_d2dPageCache.find(pageIdx);
        if (it != m_d2dPageCache.end()) {
            if (it->second.pBitmap) {
                it->second.pBitmap->Release();
            }
            m_d2dPageCache.erase(it);
        }
        auto itTile = m_d2dTileCache.find(pageIdx);
        if (itTile != m_d2dTileCache.end()) {
            if (itTile->second.pBitmap) {
                itTile->second.pBitmap->Release();
            }
            m_d2dTileCache.erase(itTile);
        }
    }
}

void PDFApp::InvalidatePageCache(int pageIdx) {
    InvalidateBasePageCache(pageIdx);
    InvalidateAnnotCache(pageIdx);
    InvalidateD2DCache(pageIdx);
}

void PDFApp::SaveCurrentSession() {
    if (!m_filePath.empty() && HasDocument()) {
        int lastPage = m_activePageIndex + 1;
        int scrollX = ContinuousCanvas::GetScrollX();
        int scrollY = ContinuousCanvas::GetScrollY();
        float zoom = std::max(SESSION_ZOOM_MIN, std::min(SESSION_ZOOM_MAX, m_zoom));
        SessionHistory::Instance().SaveSession(m_filePath, lastPage, scrollX, scrollY, zoom);
    }
}

void PDFApp::Shutdown() {
    SaveCurrentSession();
    InvalidatePageCache(-1);
    CloseDocument();
    ClearUndoRedo();
    FPDF_DestroyLibrary();
    if (m_gdiplusToken) {
        Gdiplus::GdiplusShutdown(m_gdiplusToken);
        m_gdiplusToken = 0;
    }
}

void PDFApp::SetSubWindows(HWND hRibbon, HWND hSidebar, HWND hCanvas) {
    m_hWndRibbon = hRibbon;
    m_hWndSidebar = hSidebar;
    m_hWndCanvas = hCanvas;

    if (m_hWndCanvas) {
        SetWindowTheme(m_hWndCanvas, m_isDarkMode ? L"DarkMode_Explorer" : L"Explorer", NULL);
    }
    if (m_hWndSidebar) {
        SetWindowTheme(m_hWndSidebar, m_isDarkMode ? L"DarkMode_Explorer" : L"Explorer", NULL);
    }
}

void PDFApp::ApplyUxThemeDarkMode(HWND hWnd, bool isDark) {
    typedef bool (WINAPI *fnAllowDarkModeForWindow)(HWND hWnd, bool allow);
    typedef void (WINAPI *fnRefreshImmersiveColorPolicyState)();
    typedef int (WINAPI *fnSetPreferredAppMode)(int mode); // 1 = AllowDark, 2 = ForceDark, 0 = Default

    HMODULE hUxtheme = GetModuleHandleW(L"uxtheme.dll");
    if (!hUxtheme) hUxtheme = LoadLibraryExW(L"uxtheme.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (hUxtheme) {
        // Ordinal 133: AllowDarkModeForWindow
        auto AllowDarkModeForWindow = (fnAllowDarkModeForWindow)GetProcAddress(hUxtheme, MAKEINTRESOURCEA(133));
        if (AllowDarkModeForWindow && hWnd) {
            AllowDarkModeForWindow(hWnd, isDark);
        }

        // Ordinal 135: SetPreferredAppMode (1 = AllowDark, 2 = ForceDark, 0 = Default)
        auto SetPreferredAppMode = (fnSetPreferredAppMode)GetProcAddress(hUxtheme, MAKEINTRESOURCEA(135));
        if (SetPreferredAppMode) {
            SetPreferredAppMode(isDark ? 2 : 0);
        }

        // Ordinal 104: RefreshImmersiveColorPolicyState
        auto Refresh = (fnRefreshImmersiveColorPolicyState)GetProcAddress(hUxtheme, MAKEINTRESOURCEA(104));
        if (Refresh) {
            Refresh();
        }
    }

    if (hWnd) {
        SetWindowTheme(hWnd, isDark ? L"DarkMode_Explorer" : L"Explorer", NULL);
    }
}

void PDFApp::SetWindowTitlebarTheme(HWND hWnd, bool isDark) {
    if (!hWnd) return;
    BOOL useDark = isDark ? TRUE : FALSE;
    if (FAILED(DwmSetWindowAttribute(hWnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &useDark, sizeof(useDark)))) {
        DwmSetWindowAttribute(hWnd, 19 /* DWMWA_USE_IMMERSIVE_DARK_MODE_BEFORE_20H1 */, &useDark, sizeof(useDark));
    }
    COLORREF captionColor = isDark ? RGB(26, 26, 28) : 0xFFFFFFFF;
    COLORREF captionText = isDark ? RGB(244, 244, 245) : 0xFFFFFFFF;
    DwmSetWindowAttribute(hWnd, 35 /* DWMWA_CAPTION_COLOR */, &captionColor, sizeof(captionColor));
    DwmSetWindowAttribute(hWnd, 36 /* DWMWA_TEXT_COLOR */, &captionText, sizeof(captionText));
    SetWindowPos(hWnd, NULL, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED | SWP_NOACTIVATE);
}

void PDFApp::SetDarkMode(bool dark) {
    m_isDarkMode = dark;
    SessionHistory::Instance().SetDarkMode(dark);

    if (m_hWndMain) {
        SetWindowTitlebarTheme(m_hWndMain, m_isDarkMode);
        ApplyUxThemeDarkMode(m_hWndMain, m_isDarkMode);
        if (m_hWndRibbon) ApplyUxThemeDarkMode(m_hWndRibbon, m_isDarkMode);
        if (m_hWndSidebar) ApplyUxThemeDarkMode(m_hWndSidebar, m_isDarkMode);
        if (m_hWndCanvas) ApplyUxThemeDarkMode(m_hWndCanvas, m_isDarkMode);
    }

    HWND hPrint = PDFPrinter::GetPrintDialogHwnd();
    if (hPrint && IsWindow(hPrint)) {
        PDFPrinter::UpdateDialogTheme(hPrint, m_isDarkMode);
    }

    // Apply dark scrollbars to Canvas and Sidebar
    if (m_hWndCanvas) {
        SetWindowTheme(m_hWndCanvas, m_isDarkMode ? L"DarkMode_Explorer" : L"Explorer", NULL);
    }
    if (m_hWndSidebar) {
        SetWindowTheme(m_hWndSidebar, m_isDarkMode ? L"DarkMode_Explorer" : L"Explorer", NULL);
    }

    // Instant repaint without modifying or re-rendering PDF documents (< 5ms)
    // RedrawWindow with RDW_ALLCHILDREN ensures all buttons, controls, and labels repaint immediately!
    if (m_hWndRibbon) {
        RibbonBar::UpdateUI(m_hWndRibbon);
        RedrawWindow(m_hWndRibbon, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
    }
    if (m_hWndSidebar) {
        RedrawWindow(m_hWndSidebar, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
    }
    if (m_hWndCanvas) {
        RedrawWindow(m_hWndCanvas, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
    }
}

void PDFApp::ToggleDarkMode() {
    SetDarkMode(!m_isDarkMode);
}

void PDFApp::UpdateTitleBar() {
    if (!m_hWndMain) return;
    KillTimer(m_hWndMain, 998); // Cancel any active saved notification timer
    std::wstring title = L"Feathr PDF";
    if (HasDocument()) {
        if (m_filePath.empty()) {
            title = L"New Document* - Feathr PDF";
        } else {
            size_t slash = m_filePath.find_last_of(L"\\/");
            std::wstring fname = (slash != std::wstring::npos) ? m_filePath.substr(slash + 1) : m_filePath;
            title = fname + (m_isModified ? L"* - Feathr PDF" : L" - Feathr PDF");
        }
    }
    SetWindowTextW(m_hWndMain, title.c_str());
}

void PDFApp::ShowSavedNotificationOnTitleBar() {
    if (!m_hWndMain) return;
    std::wstring fname = L"Document.pdf";
    if (!m_filePath.empty()) {
        size_t slash = m_filePath.find_last_of(L"\\/");
        fname = (slash != std::wstring::npos) ? m_filePath.substr(slash + 1) : m_filePath;
    }
    std::wstring savedTitle = fname + L" - Feathr PDF - Saved";
    SetWindowTextW(m_hWndMain, savedTitle.c_str());

    // Thiết lập Timer 10 giây (10000ms) để tự động khôi phục tiêu đề chuẩn
    SetTimer(m_hWndMain, 998, 10000, NULL);
}

void PDFApp::RefreshAllViews() {
    UpdateTitleBar();
    if (m_hWndRibbon) {
        RibbonBar::UpdateUI(m_hWndRibbon);
        RibbonBar::SetZoomSlider(m_hWndRibbon, (int)(m_zoom * 100.0f));
        RibbonBar::SetPageInfo(m_hWndRibbon, m_activePageIndex + 1, GetPageCount(), GetSelectedCount());
    }

    if (m_hWndCanvas) {
        ContinuousCanvas::UpdateScroll(m_hWndCanvas);
        InvalidateRect(m_hWndCanvas, NULL, TRUE);
        UpdateWindow(m_hWndCanvas);
    }
    if (m_hWndSidebar && m_sidebarVisible) {
        NavigationSidebar::InvalidateThumbnails(m_hWndSidebar);
        UpdateWindow(m_hWndSidebar);
    }
}

void PDFApp::ClearPages() {
    m_pages.clear();
    m_selectedPages.clear();
    m_anchorPageIndex = 0;
    m_activePageIndex = 0;
    m_baseTotalHeight = 0.0;
    m_baseMaxDisplayWidth = 0.0;
    m_baseTotalWidth = 0.0;
    m_totalLayoutHeight = 0;
    m_totalLayoutWidth = 0;
    m_maxDisplayWidth = 0;
    m_isZooming = false;
}

void PDFApp::UpdateLayoutFromActivePages() {
    m_pages.clear();
    double curY = 20.0;
    double maxW = 0.0;
    for (size_t i = 0; i < m_activePages.size(); ++i) {
        const auto& item = m_activePages[i];
        PageInfo info;
        info.widthPt = item.widthPt;
        info.heightPt = item.heightPt;
        info.baseLayoutTop = curY;
        info.baseLayoutBottom = curY + item.heightPt;
        info.layoutTop = 0;
        info.layoutBottom = 0;
        info.displayW = 0;
        info.displayH = 0;
        if (item.widthPt > maxW) maxW = item.widthPt;
        curY = info.baseLayoutBottom + 16.0;
        m_pages.push_back(info);
    }
    m_baseTotalHeight = curY + 20.0;
    m_baseMaxDisplayWidth = maxW;
    m_baseTotalWidth = maxW + 40.0;

    int count = (int)m_activePages.size();
    if (m_activePageIndex >= count) {
        m_activePageIndex = std::max(0, count - 1);
    }
    if (m_anchorPageIndex >= count) {
        m_anchorPageIndex = std::max(0, count - 1);
    }

    std::set<int> validSel;
    for (int s : m_selectedPages) {
        if (s >= 0 && s < count) validSel.insert(s);
    }
    m_selectedPages = validSel;
    if (m_selectedPages.empty() && count > 0) {
        m_selectedPages.insert(std::max(0, std::min(count - 1, m_activePageIndex)));
    }

    if (m_hWndCanvas) {
        RECT rc;
        GetClientRect(m_hWndCanvas, &rc);
        RecalculateLayout(rc.right - rc.left);
        ContinuousCanvas::UpdateScroll(m_hWndCanvas);
    }
}

void PDFApp::RecalculateLayout(int canvasWidth) {
    m_maxDisplayWidth = (int)std::round(m_baseMaxDisplayWidth * m_zoom);
    m_totalLayoutWidth = (int)std::round(m_baseTotalWidth * m_zoom);
    for (size_t i = 0; i < m_pages.size(); ++i) {
        m_pages[i].displayW = (int)std::round(m_pages[i].widthPt * m_zoom);
        m_pages[i].displayH = (int)std::round(m_pages[i].heightPt * m_zoom);
        m_pages[i].layoutTop = (int)std::round(m_pages[i].baseLayoutTop * m_zoom);
        m_pages[i].layoutBottom = m_pages[i].layoutTop + m_pages[i].displayH;
    }
    m_totalLayoutHeight = (int)std::round(m_baseTotalHeight * m_zoom);
}

void PDFApp::ClearUndoRedo() {
    m_undoStack.clear();
    m_redoStack.clear();
}

void PDFApp::RecordStateBeforeEdit() {
    if (m_activePages.empty()) return;

    m_undoStack.push_back({ m_activePages, m_activePageIndex, m_selectedPages });
    if (m_undoStack.size() > 50) {
        m_undoStack.erase(m_undoStack.begin());
    }
    m_redoStack.clear();
}

void PDFApp::CommitStateAfterEdit() {
    m_isModified = (m_activePages != m_savedPages);
    UpdateTitleBar();
    if (m_hWndRibbon) {
        RibbonBar::UpdateUI(m_hWndRibbon);
    }
}

bool PDFApp::Undo() {
    if (!CanUndo()) return false;

    m_redoStack.push_back({ m_activePages, m_activePageIndex, m_selectedPages });
    AppState prevState = m_undoStack.back();
    m_undoStack.pop_back();

    bool structureChanged = (m_activePages.size() != prevState.activePages.size());
    if (!structureChanged) {
        for (size_t i = 0; i < m_activePages.size(); ++i) {
            if (m_activePages[i].id != prevState.activePages[i].id ||
                m_activePages[i].source_file_id != prevState.activePages[i].source_file_id ||
                m_activePages[i].original_page_index != prevState.activePages[i].original_page_index ||
                std::abs(m_activePages[i].widthPt - prevState.activePages[i].widthPt) > 0.01 ||
                std::abs(m_activePages[i].heightPt - prevState.activePages[i].heightPt) > 0.01) {
                structureChanged = true;
                break;
            }
        }
    }

    if (!structureChanged) {
        // Fast path: Only annotations or page selection changed!
        std::set<int> changedPages;
        for (size_t i = 0; i < m_activePages.size(); ++i) {
            if (m_activePages[i].annotations != prevState.activePages[i].annotations) {
                changedPages.insert((int)i);
            }
        }

        m_activePages = prevState.activePages;
        m_activePageIndex = std::min(prevState.activePageIndex, (int)m_activePages.size() - 1);
        m_selectedPages = prevState.selectedPages;

        // Invalidate caches for changed pages (D2D cache includes Multiply-blended highlights)
        for (int pIdx : changedPages) {
            InvalidatePageCache(pIdx);
            if (m_hWndSidebar && m_sidebarVisible) {
                NavigationSidebar::InvalidatePageThumbnail(m_hWndSidebar, pIdx);
            }
        }

        m_isModified = (m_activePages != m_savedPages);
        UpdateTitleBar();

        if (m_hWndRibbon) {
            RibbonBar::UpdateUI(m_hWndRibbon);
        }
        if (m_hWndCanvas) {
            InvalidateRect(m_hWndCanvas, NULL, FALSE);
            UpdateWindow(m_hWndCanvas);
        }
        return true;
    }

    // Full structural Undo (page added, deleted, reordered)
    m_activePages = prevState.activePages;
    m_activePageIndex = std::min(prevState.activePageIndex, (int)m_activePages.size() - 1);
    m_selectedPages = prevState.selectedPages;

    InvalidatePageCache(-1);
    NavigationSidebar::ClearCache();
    UpdateLayoutFromActivePages();

    m_isModified = (m_activePages != m_savedPages);
    UpdateTitleBar();
    RefreshAllViews();
    return true;
}

bool PDFApp::Redo() {
    if (!CanRedo()) return false;

    m_undoStack.push_back({ m_activePages, m_activePageIndex, m_selectedPages });
    AppState nextState = m_redoStack.back();
    m_redoStack.pop_back();

    bool structureChanged = (m_activePages.size() != nextState.activePages.size());
    if (!structureChanged) {
        for (size_t i = 0; i < m_activePages.size(); ++i) {
            if (m_activePages[i].id != nextState.activePages[i].id ||
                m_activePages[i].source_file_id != nextState.activePages[i].source_file_id ||
                m_activePages[i].original_page_index != nextState.activePages[i].original_page_index ||
                std::abs(m_activePages[i].widthPt - nextState.activePages[i].widthPt) > 0.01 ||
                std::abs(m_activePages[i].heightPt - nextState.activePages[i].heightPt) > 0.01) {
                structureChanged = true;
                break;
            }
        }
    }

    if (!structureChanged) {
        // Fast path: Only annotations or page selection changed!
        std::set<int> changedPages;
        for (size_t i = 0; i < m_activePages.size(); ++i) {
            if (m_activePages[i].annotations != nextState.activePages[i].annotations) {
                changedPages.insert((int)i);
            }
        }

        m_activePages = nextState.activePages;
        m_activePageIndex = std::min(nextState.activePageIndex, (int)m_activePages.size() - 1);
        m_selectedPages = nextState.selectedPages;

        // Invalidate caches for changed pages (D2D cache includes Multiply-blended highlights)
        for (int pIdx : changedPages) {
            InvalidatePageCache(pIdx);
            if (m_hWndSidebar && m_sidebarVisible) {
                NavigationSidebar::InvalidatePageThumbnail(m_hWndSidebar, pIdx);
            }
        }

        m_isModified = (m_activePages != m_savedPages);
        UpdateTitleBar();

        if (m_hWndRibbon) {
            RibbonBar::UpdateUI(m_hWndRibbon);
        }
        if (m_hWndCanvas) {
            InvalidateRect(m_hWndCanvas, NULL, FALSE);
            UpdateWindow(m_hWndCanvas);
        }
        return true;
    }

    // Full structural Redo
    m_activePages = nextState.activePages;
    m_activePageIndex = std::min(nextState.activePageIndex, (int)m_activePages.size() - 1);
    m_selectedPages = nextState.selectedPages;

    InvalidatePageCache(-1);
    NavigationSidebar::ClearCache();
    UpdateLayoutFromActivePages();

    m_isModified = (m_activePages != m_savedPages);
    UpdateTitleBar();
    RefreshAllViews();
    return true;
}

bool PDFApp::PromptSaveIfModified() {
    if (!HasDocument() || !m_isModified) return true;
    int ret = MessageBoxW(m_hWndMain,
        L"The document has unsaved changes.\nDo you want to save changes before opening another file?",
        L"FeathrPDF", MB_YESNOCANCEL | MB_ICONQUESTION);
    if (ret == IDCANCEL) return false;
    if (ret == IDYES) {
        if (!SaveDocument()) return false;
    }
    return true;
}

void PDFApp::OpenFileFromUI(const std::wstring& filePath, bool forceNewWindow) {
    if (filePath.empty()) return;
    if (forceNewWindow && HasDocument()) {
        WCHAR exePath[MAX_PATH] = { 0 };
        if (GetModuleFileNameW(NULL, exePath, MAX_PATH) > 0) {
            std::wstring params = L"\"" + filePath + L"\"";
            ShellExecuteW(NULL, L"open", exePath, params.c_str(), NULL, SW_SHOWNORMAL);
            return;
        }
    }
    if (!PromptSaveIfModified()) return;
    OpenDocument(filePath);
}

void PDFApp::OpenInNewWindowOrCurrent(const std::wstring& filePath) {
    if (filePath.empty()) return;
    if (HasDocument()) {
        WCHAR exePath[MAX_PATH] = { 0 };
        if (GetModuleFileNameW(NULL, exePath, MAX_PATH) > 0) {
            std::wstring params = L"\"" + filePath + L"\"";
            ShellExecuteW(NULL, L"open", exePath, params.c_str(), NULL, SW_SHOWNORMAL);
            return;
        }
    }
    OpenDocument(filePath);
}

bool PDFApp::OpenDocument(const std::wstring& filePath) {
    SaveCurrentSession();
    CloseDocument();

    int len = WideCharToMultiByte(CP_UTF8, 0, filePath.c_str(), -1, NULL, 0, NULL, NULL);
    std::string u8(len, 0);
    WideCharToMultiByte(CP_UTF8, 0, filePath.c_str(), -1, &u8[0], len, NULL, NULL);

    FPDF_DOCUMENT doc = FPDF_LoadDocument(u8.c_str(), NULL);
    if (!doc) {
        MessageBoxW(m_hWndMain, L"Cannot open PDF file! The file may be damaged or password protected.", L"Open File Error", MB_OK | MB_ICONERROR);
        return false;
    }

    m_filePath = filePath;
    int pageCount = FPDF_GetPageCount(doc);
    int docId = ++m_nextDocId;
    m_docStore[docId] = { docId, filePath, doc, pageCount };

    // Query each page's actual dimensions dynamically via PDFium
    m_activePages.clear();
    m_activePages.reserve(pageCount);
    for (int i = 0; i < pageCount; ++i) {
        PageItem item;
        item.id = ++m_nextPageId;
        item.source_file_id = docId;
        item.original_page_index = i;
        item.is_blank_page = false;
        item.baseRotation = -1;
        item.rotationDelta = 0;
        FS_SIZEF sz = { 595.28f, 841.89f };
        if (FPDF_GetPageSizeByIndexF(doc, i, &sz) && sz.width > 1.0f && sz.height > 1.0f) {
            item.widthPt = (double)sz.width;
            item.heightPt = (double)sz.height;
        } else {
            item.widthPt = 595.28;
            item.heightPt = 841.89;
        }
        LoadHighlightAnnotationsFromPage(doc, i, item, m_nextAnnotId);
        m_activePages.push_back(item);
    }

    m_savedPages = m_activePages;
    m_isModified = false;

    m_zoom = 1.0f;
    UpdateLayoutFromActivePages();

    // Silent Auto-Resume: restore page / exact scroll offsets / zoom from session history
    // BEFORE the first viewport paint, so the user lands directly where they left off.
    // No toast, no prompt, no extra click.
    bool resumed = RestoreSessionView();

    if (!resumed) {
        SelectPageSingle(0);
        ContinuousCanvas::ScrollToPage(m_hWndCanvas, 0);
    }

    ClearUndoRedo();
    RefreshAllViews();

    if (m_hWndSidebar && m_sidebarVisible) {
        NavigationSidebar::ScrollToPage(m_hWndSidebar, m_activePageIndex);
    }

    SaveCurrentSession();

    // Post-Operation Memory Trimming: immediately drop RAM to floor
    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
    return true;
}

// ---------------------------------------------------------------------------
// Silent Auto-Resume
// ---------------------------------------------------------------------------
// Restores the last reading position of the document that was just loaded.
// Everything happens synchronously inside OpenDocument(), before the canvas is
// painted even once, so the first frame the user sees is already the resumed
// one (zero delay, zero clicks, no toast).
bool PDFApp::RestoreSessionView() {
    if (!HasDocument() || m_filePath.empty()) return false;

    SessionItem session;
    if (!SessionHistory::Instance().GetSession(m_filePath, session)) return false;

    const int pageCount = (int)m_activePages.size();
    if (pageCount <= 0) return false;

    // 1. Validate the page index against the CURRENT page count: the file may have
    //    been replaced/edited externally, so the stored page may no longer exist.
    int pageIndex = session.lastPage - 1;
    if (pageIndex < 0) pageIndex = 0;
    if (pageIndex > pageCount - 1) pageIndex = pageCount - 1;

    // 2. Clamp the restored zoom into safe bounds (25% .. 500%) and reject NaN/garbage.
    float zoom = session.zoom;
    if (!(zoom >= SESSION_ZOOM_MIN)) zoom = 1.0f; // catches NaN, 0 and negatives
    zoom = std::max(SESSION_ZOOM_MIN, std::min(SESSION_ZOOM_MAX, zoom));

    m_zoom = zoom;
    UpdateLayoutFromActivePages(); // rebuild page layout at the restored zoom

    // 3. Restore the selection/active page without triggering a repaint.
    m_selectedPages.clear();
    m_selectedPages.insert(pageIndex);
    m_anchorPageIndex = pageIndex;
    m_activePageIndex = pageIndex;

    // 4. Restore the exact scroll offset (device pixels, same zoom => same offset).
    int targetX = std::max(0, session.scrollX);
    int targetY = std::max(0, session.scrollY);
    if (targetY == 0 && pageIndex > 0) {
        // Legacy / inconsistent record (page > 1 but no vertical offset saved):
        // fall back to the top of the saved page instead of the top of the document.
        targetY = std::max(0, m_pages[pageIndex].layoutTop - 15);
    }

    if (m_hWndCanvas && IsWindow(m_hWndCanvas)) {
        ContinuousCanvas::RestoreScroll(m_hWndCanvas, targetX, targetY);
    }

    // 5. Keep the active page in sync with what is actually visible at that offset.
    int viewScrollX = 0, viewScrollY = 0, clientW = 0, clientH = 0;
    ContinuousCanvas::GetViewportInfo(m_hWndCanvas, viewScrollX, viewScrollY, clientW, clientH);
    if (clientH > 0) {
        UpdateActivePageFromScroll(viewScrollY, clientH);
    }

    return true;
}

bool PDFApp::NewBlankDocument() {
    CloseDocument();

    PageItem item;
    item.id = ++m_nextPageId;
    item.source_file_id = 0;
    item.original_page_index = -1;
    item.is_blank_page = true;
    item.widthPt = 595.28;
    item.heightPt = 841.89;
    m_activePages.push_back(item);

    m_filePath = L"";
    m_savedPages = m_activePages;
    m_isModified = true;
    m_zoom = 1.0f;

    UpdateLayoutFromActivePages();
    SelectPageSingle(0);
    ContinuousCanvas::ResetScroll();
    ClearUndoRedo();
    RefreshAllViews();
    return true;
}

bool PDFApp::SaveDocument(const std::wstring& filePath) {
    if (m_activePages.empty()) return false;

    std::wstring savePath = filePath.empty() ? m_filePath : filePath;
    if (savePath.empty()) {
        return SaveDocumentAs();
    }

    // Create destination PDF document
    FPDF_DOCUMENT destDoc = FPDF_CreateNewDocument();
    if (!destDoc) {
        MessageBoxW(m_hWndMain, L"Failed to initialize destination document for saving!", L"Save Error", MB_OK | MB_ICONERROR);
        return false;
    }

    for (size_t i = 0; i < m_activePages.size(); ++i) {
        const PageItem& item = m_activePages[i];
        FPDF_PAGE p = NULL;
        if (item.is_blank_page) {
            p = FPDFPage_New(destDoc, (int)i, item.widthPt, item.heightPt);
        } else {
            auto itDoc = m_docStore.find(item.source_file_id);
            if (itDoc != m_docStore.end() && itDoc->second.doc) {
                int pageIdx = item.original_page_index;
                FPDF_ImportPagesByIndex(destDoc, itDoc->second.doc, &pageIdx, 1, (int)i);
                p = FPDF_LoadPage(destDoc, (int)i);
            } else {
                p = FPDFPage_New(destDoc, (int)i, item.widthPt, item.heightPt);
            }
        }

        if (p) {
            if (!item.is_blank_page && item.rotationDelta != 0) {
                int baseRot = FPDFPage_GetRotation(p);
                if (baseRot < 0) baseRot = 0;
                FPDFPage_SetRotation(p, (baseRot + item.rotationDelta) % 4);
            }
            WriteAnnotationsToPdfPage(p, item);
            FPDF_ClosePage(p);
        }
    }

    WCHAR tempPath[MAX_PATH];
    WCHAR tempFile[MAX_PATH];
    GetTempPathW(MAX_PATH, tempPath);
    GetTempFileNameW(tempPath, L"pdf", 0, tempFile);

    HANDLE hFile = CreateFileW(tempFile, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) {
        FPDF_CloseDocument(destDoc);
        MessageBoxW(m_hWndMain, L"Failed to create temporary file while saving!", L"Save Error", MB_OK | MB_ICONERROR);
        return false;
    }

    StreamingFileWriter writer;
    writer.version = 1;
    writer.WriteBlock = WriteBlock;
    writer.hFile = hFile;

    FPDF_BOOL ok = FPDF_SaveAsCopy(destDoc, &writer, 0);
    CloseHandle(hFile);
    FPDF_CloseDocument(destDoc);

    if (!ok) {
        DeleteFileW(tempFile);
        MessageBoxW(m_hWndMain, L"Failed to save PDF document!", L"Save Error", MB_OK | MB_ICONERROR);
        return false;
    }

    // Close any source documents locking savePath
    for (auto& pair : m_docStore) {
        if (pair.second.doc) {
            FPDF_CloseDocument(pair.second.doc);
            pair.second.doc = NULL;
        }
    }
    m_docStore.clear();

    if (!CopyFileW(tempFile, savePath.c_str(), FALSE)) {
        DWORD err = GetLastError();
        DeleteFileW(tempFile);
        std::wstring errMsg = (err == ERROR_ACCESS_DENIED)
            ? L"Permission denied when saving to this location. Please choose another folder or check Windows Controlled Folder Access."
            : (L"Failed to write PDF file (Error " + std::to_wstring(err) + L").");
        MessageBoxW(m_hWndMain, errMsg.c_str(), L"Save Error", MB_OK | MB_ICONERROR);
        return false;
    }
    DeleteFileW(tempFile);

    // Reopen the saved document as the single primary source document
    m_filePath = savePath;
    int len = WideCharToMultiByte(CP_UTF8, 0, m_filePath.c_str(), -1, NULL, 0, NULL, NULL);
    std::string u8(len, 0);
    WideCharToMultiByte(CP_UTF8, 0, m_filePath.c_str(), -1, &u8[0], len, NULL, NULL);

    FPDF_DOCUMENT newDoc = FPDF_LoadDocument(u8.c_str(), NULL);
    if (!newDoc) {
        MessageBoxW(m_hWndMain, L"Failed to reload document after saving!", L"Error", MB_OK | MB_ICONERROR);
        return false;
    }

    int newPageCount = FPDF_GetPageCount(newDoc);
    int newDocId = ++m_nextDocId;
    m_docStore[newDocId] = { newDocId, m_filePath, newDoc, newPageCount };

    // Per-page metric parsing on re-opened doc:
    m_activePages.clear();
    m_activePages.reserve(newPageCount);
    for (int i = 0; i < newPageCount; ++i) {
        PageItem item;
        item.id = ++m_nextPageId;
        item.source_file_id = newDocId;
        item.original_page_index = i;
        item.is_blank_page = false;
        item.baseRotation = -1;
        item.rotationDelta = 0;
        FS_SIZEF sz = { 595.28f, 841.89f };
        if (FPDF_GetPageSizeByIndexF(newDoc, i, &sz) && sz.width > 1.0f && sz.height > 1.0f) {
            item.widthPt = (double)sz.width;
            item.heightPt = (double)sz.height;
        } else {
            item.widthPt = 595.28;
            item.heightPt = 841.89;
        }
        LoadHighlightAnnotationsFromPage(newDoc, i, item, m_nextAnnotId);
        m_activePages.push_back(item);
    }

    m_savedPages = m_activePages;
    m_copiedPageIndices.clear();
    m_copiedPageSpecs.clear();
    m_pasteDocId = 0;
    m_isModified = false;
    ClearUndoRedo();

    InvalidatePageCache(-1);
    UpdateLayoutFromActivePages();
    RefreshAllViews();

    // Hiển thị thông báo Saved trên Titlebar trong 10 giây
    ShowSavedNotificationOnTitleBar();

    // Post-Operation Memory Trimming: release all temp working set memory
    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
    return true;
}

static void OpenInExplorer(const std::wstring& path, bool selectFile) {
    if (path.empty()) return;
    if (selectFile) {
        PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(path.c_str());
        if (pidl) {
            HRESULT hr = SHOpenFolderAndSelectItems(pidl, 0, NULL, 0);
            ILFree(pidl);
            if (SUCCEEDED(hr)) return;
        }
        ShellExecuteW(NULL, L"open", L"explorer.exe", (L"/select,\"" + path + L"\"").c_str(), NULL, SW_SHOWNORMAL);
    } else {
        ShellExecuteW(NULL, L"open", path.c_str(), NULL, NULL, SW_SHOWNORMAL);
    }
}

bool PDFApp::SaveDocumentAs() {
    if (m_activePages.empty()) return false;

    OPENFILENAMEW ofn = { sizeof(OPENFILENAMEW) };
    WCHAR szFile[MAX_PATH] = { 0 }; // Không copy tên file hiện tại vào szFile (đặt szFile[0] = L'\0')
    ofn.hwndOwner = m_hWndMain;
    ofn.lpstrFile = szFile;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrFilter = L"PDF Document (*.pdf)\0*.pdf\0All Files (*.*)\0*.*\0";
    ofn.nFilterIndex = 1;
    ofn.lpstrDefExt = L"pdf";
    ofn.Flags = OFN_PATHMUSTEXIST | OFN_OVERWRITEPROMPT | OFN_NOCHANGEDIR | OFN_NOTESTFILECREATE;

    if (GetSaveFileNameW(&ofn)) {
        std::wstring targetPath = szFile;
        // Kiểm tra nếu chuỗi đường dẫn chưa kết thúc bằng ".pdf" (không phân biệt hoa thường)
        bool endsWithPdf = false;
        if (targetPath.length() >= 4) {
            std::wstring ext = targetPath.substr(targetPath.length() - 4);
            std::transform(ext.begin(), ext.end(), ext.begin(), ::towlower);
            if (ext == L".pdf") {
                endsWithPdf = true;
            }
        }
        if (!endsWithPdf) {
            // Kiểm tra xem có extension nào ở cuối không (dấu chấm sau dấu gạch chéo cuối cùng)
            size_t lastSlash = targetPath.find_last_of(L"\\/");
            size_t lastDot = targetPath.find_last_of(L".");
            if (lastDot == std::wstring::npos || (lastSlash != std::wstring::npos && lastDot < lastSlash)) {
                // Người dùng không gõ đuôi -> tự động thêm .pdf vào cuối
                targetPath += L".pdf";
            }
        }
        return SaveDocument(targetPath);
    }
    return false;
}

void PDFApp::CloseDocument() {
    SaveCurrentSession();
    InvalidatePageCache(-1);
    for (auto& pair : m_docStore) {
        if (pair.second.doc) {
            FPDF_CloseDocument(pair.second.doc);
            pair.second.doc = NULL;
        }
    }
    m_docStore.clear();
    m_activePages.clear();
    m_savedPages.clear();
    m_copiedPageIndices.clear();
    m_copiedPageSpecs.clear();
    m_pasteDocId = 0;
    ClearUndoRedo();
    m_filePath = L"";
    m_isModified = false;
    ClearPages();
    RefreshAllViews();
    UpdateTitleBar();
    if (m_hWndRibbon) {
        RibbonBar::UpdateUI(m_hWndRibbon);
    }
}

void PDFApp::AddBlankPage(int afterIndex) {
    if (m_activePages.empty()) {
        NewBlankDocument();
        return;
    }

    RecordStateBeforeEdit();
    InvalidatePageCache(-1);

    int insertIdx = (afterIndex >= 0) ? afterIndex + 1 : (m_activePageIndex + 1);
    insertIdx = std::max(0, std::min((int)m_activePages.size(), insertIdx));

    PageItem item;
    item.id = ++m_nextPageId;
    item.source_file_id = 0;
    item.original_page_index = -1;
    item.is_blank_page = true;
    item.widthPt = 595.28;
    item.heightPt = 841.89;

    m_activePages.insert(m_activePages.begin() + insertIdx, item);
    m_isModified = true;

    UpdateLayoutFromActivePages();
    SelectPageSingle(insertIdx);
    GoToPage(insertIdx + 1);
    CommitStateAfterEdit();
    RefreshAllViews();
}

void PDFApp::AppendPdfFiles() {
    if (m_activePages.empty()) {
        OPENFILENAMEW ofn = { sizeof(OPENFILENAMEW) };
        WCHAR szFile[MAX_PATH] = { 0 };
        ofn.hwndOwner = m_hWndMain;
        ofn.lpstrFile = szFile;
        ofn.nMaxFile = MAX_PATH;
        ofn.lpstrFilter = L"PDF Documents (*.pdf)\0*.pdf\0All Files (*.*)\0*.*\0";
        ofn.nFilterIndex = 1;
        ofn.Flags = OFN_PATHMUSTEXIST | OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
        if (GetOpenFileNameW(&ofn)) {
            OpenDocument(szFile);
        }
        return;
    }

    std::vector<WCHAR> buffer(65536, 0);
    OPENFILENAMEW ofn = { sizeof(OPENFILENAMEW) };
    ofn.hwndOwner = m_hWndMain;
    ofn.lpstrFile = buffer.data();
    ofn.nMaxFile = (DWORD)buffer.size();
    ofn.lpstrFilter = L"PDF Documents (*.pdf)\0*.pdf\0All Files (*.*)\0*.*\0";
    ofn.nFilterIndex = 1;
    ofn.lpstrTitle = L"Select one or more PDF files to append...";
    ofn.Flags = OFN_PATHMUSTEXIST | OFN_FILEMUSTEXIST | OFN_ALLOWMULTISELECT | OFN_EXPLORER | OFN_NOCHANGEDIR;

    if (!GetOpenFileNameW(&ofn)) {
        return;
    }

    std::vector<std::wstring> filesToAppend;
    const WCHAR* p = buffer.data();
    std::wstring firstPath = p;
    p += firstPath.length() + 1;

    if (*p == L'\0') {
        filesToAppend.push_back(firstPath);
    } else {
        std::wstring dir = firstPath;
        while (*p != L'\0') {
            std::wstring filename = p;
            std::wstring fullPath = dir + L"\\" + filename;
            filesToAppend.push_back(fullPath);
            p += filename.length() + 1;
        }
    }

    if (filesToAppend.empty()) return;

    RecordStateBeforeEdit();

    int totalAppendedPages = 0;
    for (const auto& filePath : filesToAppend) {
        int len = WideCharToMultiByte(CP_UTF8, 0, filePath.c_str(), -1, NULL, 0, NULL, NULL);
        std::string u8(len, 0);
        WideCharToMultiByte(CP_UTF8, 0, filePath.c_str(), -1, &u8[0], len, NULL, NULL);

        FPDF_DOCUMENT srcDoc = FPDF_LoadDocument(u8.c_str(), NULL);
        if (!srcDoc) continue;

        int srcCount = FPDF_GetPageCount(srcDoc);
        if (srcCount > 0) {
            int docId = ++m_nextDocId;
            m_docStore[docId] = { docId, filePath, srcDoc, srcCount };

            for (int i = 0; i < srcCount; ++i) {
                PageItem item;
                item.id = ++m_nextPageId;
                item.source_file_id = docId;
                item.original_page_index = i;
                item.is_blank_page = false;
                item.baseRotation = -1;
                item.rotationDelta = 0;
                FS_SIZEF sz = { 595.28f, 841.89f };
                if (FPDF_GetPageSizeByIndexF(srcDoc, i, &sz) && sz.width > 1.0f && sz.height > 1.0f) {
                    item.widthPt = (double)sz.width;
                    item.heightPt = (double)sz.height;
                } else {
                    item.widthPt = 595.28;
                    item.heightPt = 841.89;
                }
                LoadHighlightAnnotationsFromPage(srcDoc, i, item, m_nextAnnotId);
                m_activePages.push_back(item);
            }
            totalAppendedPages += srcCount;
        } else {
            FPDF_CloseDocument(srcDoc);
        }
    }

    if (totalAppendedPages == 0) {
        MessageBoxW(m_hWndMain, L"Failed to insert pages from the selected files!", L"Notice", MB_OK | MB_ICONWARNING);
        return;
    }

    m_isModified = true;
    UpdateLayoutFromActivePages();
    CommitStateAfterEdit();
    RefreshAllViews();

    // Post-Operation Memory Trimming:
    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);

    std::wstring msg = L"Successfully appended " + std::to_wstring(totalAppendedPages) + 
        L" new page(s) to the document!\nTotal pages: " + std::to_wstring(GetPageCount());
    MessageBoxW(m_hWndMain, msg.c_str(), L"Pages Appended", MB_OK | MB_ICONINFORMATION);
}

void PDFApp::DeleteSelectedPages() {
    if (m_activePages.empty()) return;
    if (m_selectedPages.empty()) {
        if (m_activePageIndex >= 0 && m_activePageIndex < (int)m_activePages.size()) {
            m_selectedPages.insert(m_activePageIndex);
        } else {
            return;
        }
    }

    int selCount = (int)m_selectedPages.size();
    if (selCount <= 0) return;

    if (selCount > 1) {
        std::wstring confirmMsg = L"Are you sure you want to delete the selected " + std::to_wstring(selCount) + L" page(s)?";
        if (MessageBoxW(m_hWndMain, confirmMsg.c_str(), L"Confirm Delete", MB_YESNO | MB_ICONQUESTION) != IDYES) {
            return;
        }
    }

    RecordStateBeforeEdit();
    InvalidatePageCache(-1);

    std::vector<PageItem> remaining;
    remaining.reserve(m_activePages.size());
    for (size_t i = 0; i < m_activePages.size(); ++i) {
        if (!m_selectedPages.count((int)i)) {
            remaining.push_back(m_activePages[i]);
        }
    }

    if (remaining.empty()) {
        PageItem item;
        item.id = ++m_nextPageId;
        item.source_file_id = 0;
        item.original_page_index = -1;
        item.is_blank_page = true;
        item.widthPt = 595.28;
        item.heightPt = 841.89;
        remaining.push_back(item);
    }

    m_activePages = remaining;
    m_isModified = true;

    UpdateLayoutFromActivePages();
    SelectPageSingle(std::min(m_activePageIndex, (int)m_activePages.size() - 1));
    CommitStateAfterEdit();
    RefreshAllViews();
}

void PDFApp::MovePage(int srcIndex, int destIndex) {
    if (m_activePages.empty()) return;
    int total = GetPageCount();
    if (srcIndex < 0 || srcIndex >= total || destIndex < 0 || destIndex > total) return;
    SelectPageSingle(srcIndex);
    MoveSelectedPages(destIndex);
}

bool PDFApp::MoveSelectedPages(int destIndex) {
    if (m_activePages.empty() || m_selectedPages.empty()) return false;
    int total = (int)m_activePages.size();
    if (destIndex < 0 || destIndex > total) return false;

    std::vector<int> selIndices(m_selectedPages.begin(), m_selectedPages.end());

    int countSelBefore = 0;
    for (int s : selIndices) {
        if (s < destIndex) countSelBefore++;
    }
    int insertPos = destIndex - countSelBefore;

    bool isNoOp = true;
    for (size_t k = 0; k < selIndices.size(); ++k) {
        if (selIndices[k] != insertPos + (int)k) {
            isNoOp = false;
            break;
        }
    }
    if (isNoOp) return false;

    RecordStateBeforeEdit();
    InvalidatePageCache(-1);

    std::vector<PageItem> selectedItems;
    std::vector<PageItem> unselectedItems;
    for (size_t i = 0; i < m_activePages.size(); ++i) {
        if (m_selectedPages.count((int)i)) {
            selectedItems.push_back(m_activePages[i]);
        } else {
            unselectedItems.push_back(m_activePages[i]);
        }
    }

    insertPos = std::max(0, std::min((int)unselectedItems.size(), insertPos));
    unselectedItems.insert(unselectedItems.begin() + insertPos, selectedItems.begin(), selectedItems.end());
    m_activePages = unselectedItems;

    m_selectedPages.clear();
    for (size_t k = 0; k < selectedItems.size(); ++k) {
        m_selectedPages.insert(insertPos + (int)k);
    }
    m_activePageIndex = insertPos;
    m_anchorPageIndex = insertPos;

    m_isModified = true;
    UpdateLayoutFromActivePages();
    CommitStateAfterEdit();
    RefreshAllViews();

    if (m_hWndCanvas) {
        ContinuousCanvas::ScrollToPage(m_hWndCanvas, insertPos);
    }
    if (m_hWndSidebar && m_sidebarVisible) {
        NavigationSidebar::ScrollToPage(m_hWndSidebar, insertPos);
    }
    PruneCache(insertPos);
    return true;
}

bool PDFApp::MoveSelectedPagesUp() {
    if (m_activePages.empty() || m_selectedPages.empty()) return false;
    int firstSel = *m_selectedPages.begin();
    if (firstSel <= 0) return false;
    return MoveSelectedPages(firstSel - 1);
}

bool PDFApp::MoveSelectedPagesDown() {
    if (m_activePages.empty() || m_selectedPages.empty()) return false;
    int lastSel = *m_selectedPages.rbegin();
    int total = GetPageCount();
    if (lastSel >= total - 1) return false;
    return MoveSelectedPages(lastSel + 2);
}

static void RotatePointBySteps(float& x, float& y, double oldW, double oldH, int stepsCW) {
    int s = ((stepsCW % 4) + 4) % 4;
    if (s == 1) {
        float nx = y;
        float ny = (float)(oldW - x);
        x = nx;
        y = ny;
    } else if (s == 2) {
        x = (float)(oldW - x);
        y = (float)(oldH - y);
    } else if (s == 3) {
        float nx = (float)(oldH - y);
        float ny = x;
        x = nx;
        y = ny;
    }
}

void PDFApp::RotateSelectedPages(int deltaSteps) {
    if (m_activePages.empty()) return;
    if (m_selectedPages.empty()) {
        if (m_activePageIndex >= 0 && m_activePageIndex < (int)m_activePages.size()) {
            m_selectedPages.insert(m_activePageIndex);
        } else {
            return;
        }
    }

    int normSteps = ((deltaSteps % 4) + 4) % 4;
    if (normSteps == 0) return;

    RecordStateBeforeEdit();
    InvalidatePageCache(-1);

    for (int pageIdx : m_selectedPages) {
        if (pageIdx < 0 || pageIdx >= (int)m_activePages.size()) continue;
        PageItem& item = m_activePages[pageIdx];
        double oldW = item.widthPt;
        double oldH = item.heightPt;

        item.rotationDelta = (item.rotationDelta + normSteps) % 4;

        if (!item.is_blank_page) {
            FPDF_DOCUMENT doc = nullptr;
            auto itDoc = m_docStore.find(item.source_file_id);
            if (itDoc != m_docStore.end() && itDoc->second.doc) {
                doc = itDoc->second.doc;
            }
            if (doc) {
                int pageCount = FPDF_GetPageCount(doc);
                int safeIdx = std::max(0, std::min(pageCount - 1, item.original_page_index));
                FPDF_PAGE p = FPDF_LoadPage(doc, safeIdx);
                if (p) {
                    if (item.baseRotation < 0) {
                        item.baseRotation = FPDFPage_GetRotation(p);
                        if (item.baseRotation < 0) item.baseRotation = 0;
                    }
                    int newRot = (item.baseRotation + item.rotationDelta) % 4;
                    FPDFPage_SetRotation(p, newRot);
                    float realW = FPDF_GetPageWidthF(p);
                    float realH = FPDF_GetPageHeightF(p);
                    if (realW > 1.0f && realH > 1.0f) {
                        item.widthPt = (double)realW;
                        item.heightPt = (double)realH;
                    } else if (normSteps % 2 == 1) {
                        std::swap(item.widthPt, item.heightPt);
                    }
                    FPDF_ClosePage(p);
                }
            }
        } else {
            if (normSteps % 2 == 1) {
                std::swap(item.widthPt, item.heightPt);
            }
        }

        // Transform any in-memory annotations to match new rotated visual bounds
        for (auto& a : item.annotations) {
            if (a.type == ANNOT_HIGHLIGHT) {
                auto rotateRect = [&](float& x1, float& y1, float& x2, float& y2) {
                    float cx1 = x1, cy1 = y1, cx2 = x2, cy2 = y2;
                    RotatePointBySteps(cx1, cy1, oldW, oldH, normSteps);
                    RotatePointBySteps(cx2, cy2, oldW, oldH, normSteps);
                    x1 = std::min(cx1, cx2);
                    x2 = std::max(cx1, cx2);
                    y1 = std::min(cy1, cy2);
                    y2 = std::max(cy1, cy2);
                };
                rotateRect(a.rectX1, a.rectY1, a.rectX2, a.rectY2);
                for (auto& r : a.rects) {
                    float rx1 = r.left, ry1 = r.bottom, rx2 = r.right, ry2 = r.top;
                    rotateRect(rx1, ry1, rx2, ry2);
                    r.left = rx1; r.bottom = ry1; r.right = rx2; r.top = ry2;
                }
            } else {
                for (auto& pt : a.points) {
                    RotatePointBySteps(pt.x, pt.y, oldW, oldH, normSteps);
                }
            }
        }
    }

    m_isModified = (m_activePages != m_savedPages);
    UpdateLayoutFromActivePages();
    CommitStateAfterEdit();
    RefreshAllViews();
    TrimWorkingSetMemory();
}

void PDFApp::CopySelectedPages() {
    if (!HasDocument() || m_activePages.empty()) return;

    std::vector<int> sel;
    for (int idx : m_selectedPages) {
        if (idx >= 0 && idx < (int)m_activePages.size()) {
            sel.push_back(idx);
        }
    }
    if (sel.empty() && m_activePageIndex >= 0 && m_activePageIndex < (int)m_activePages.size()) {
        sel.push_back(m_activePageIndex);
    }
    if (sel.empty()) return;

    // 1. Store selected page indices and snapshots in internal buffer for PDF duplication
    m_copiedPageIndices = sel;
    m_copiedPageSpecs.clear();
    m_copiedPageSpecs.reserve(sel.size());
    for (int idx : sel) {
        const PageItem& item = m_activePages[idx];
        CopiedPageSpec spec;
        spec.activeIdxSnapshot = idx;
        spec.source_file_id = item.source_file_id;
        spec.original_page_index = item.original_page_index;
        spec.is_blank_page = item.is_blank_page;
        spec.baseRotation = item.baseRotation;
        spec.rotationDelta = item.rotationDelta;
        spec.widthPt = item.widthPt;
        spec.heightPt = item.heightPt;
        spec.annotations = item.annotations;
        m_copiedPageSpecs.push_back(std::move(spec));
    }

    // 2. Render primary selected page at 180 DPI (within 150-200 DPI), encode clean JPEG,
    //    and push universal 24-bpp bottom-up CF_DIB to Windows Clipboard
    int primaryIdx = sel[0];
    const PageItem& primaryItem = m_activePages[primaryIdx];
    double ptW = primaryItem.widthPt;
    double ptH = primaryItem.heightPt;

    const double dpi = 180.0;
    int targetW = std::max(1, (int)std::round(ptW * (dpi / 72.0)));
    int targetH = std::max(1, (int)std::round(ptH * (dpi / 72.0)));

    FPDF_BITMAP bmp = FPDFBitmap_Create(targetW, targetH, 0);
    if (!bmp) return;
    FPDFBitmap_FillRect(bmp, 0, 0, targetW, targetH, 0xFFFFFFFF);

    if (!primaryItem.is_blank_page) {
        auto itDoc = m_docStore.find(primaryItem.source_file_id);
        if (itDoc != m_docStore.end() && itDoc->second.doc) {
            int pageCount = FPDF_GetPageCount(itDoc->second.doc);
            int safeIdx = std::max(0, std::min(pageCount - 1, primaryItem.original_page_index));
            FPDF_PAGE p = FPDF_LoadPage(itDoc->second.doc, safeIdx);
            if (p) {
                EnsurePageRotation(p, primaryItem);
                FPDF_RenderPageBitmap(bmp, p, 0, 0, targetW, targetH, 0, FPDF_ANNOT);
                FPDF_ClosePage(p);
            }
        }
    }

    const void* buf = FPDFBitmap_GetBuffer(bmp);
    int stride = FPDFBitmap_GetStride(bmp);

    ApplyMultiplyHighlightsToPixelBuffer((BYTE*)buf, stride, 0, 0, targetW, targetH, targetW, targetH, primaryItem);

    {
        Gdiplus::Bitmap gdiBmp(targetW, targetH, stride, PixelFormat32bppRGB, (BYTE*)buf);
        if (!primaryItem.annotations.empty()) {
            Gdiplus::Graphics g(&gdiBmp);
            g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
            RenderAnnotationsToGraphics(g, primaryIdx, targetW, targetH, false);
        }

        // Encode as clean JPEG in an in-memory IStream
        CLSID jpgClsid;
        bool clipboardOk = false;
        if (GetEncoderClsid(L"image/jpeg", &jpgClsid) >= 0) {
            IStream* pStream = nullptr;
            if (SUCCEEDED(CreateStreamOnHGlobal(NULL, TRUE, &pStream)) && pStream) {
                ULONG quality = 92;
                Gdiplus::EncoderParameters encoderParams;
                encoderParams.Count = 1;
                encoderParams.Parameter[0].Guid = Gdiplus::EncoderQuality;
                encoderParams.Parameter[0].Type = Gdiplus::EncoderParameterValueTypeLong;
                encoderParams.Parameter[0].NumberOfValues = 1;
                encoderParams.Parameter[0].Value = &quality;

                if (gdiBmp.Save(pStream, &jpgClsid, &encoderParams) == Gdiplus::Ok) {
                    LARGE_INTEGER zero = {};
                    pStream->Seek(zero, STREAM_SEEK_SET, NULL);
                    Gdiplus::Bitmap jpgDecoded(pStream);
                    if (jpgDecoded.GetLastStatus() == Gdiplus::Ok) {
                        UINT w = jpgDecoded.GetWidth();
                        UINT h = jpgDecoded.GetHeight();
                        Gdiplus::Rect lockRc(0, 0, (INT)w, (INT)h);
                        Gdiplus::BitmapData bd;
                        if (jpgDecoded.LockBits(&lockRc, Gdiplus::ImageLockModeRead, PixelFormat24bppRGB, &bd) == Gdiplus::Ok) {
                            DWORD dibRowStride = (((DWORD)w * 3 + 3) & ~3);
                            DWORD imageSize = dibRowStride * (DWORD)h;
                            HGLOBAL hDib = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + imageSize);
                            if (hDib) {
                                BYTE* pDib = (BYTE*)GlobalLock(hDib);
                                if (pDib) {
                                    BITMAPINFOHEADER* bih = (BITMAPINFOHEADER*)pDib;
                                    memset(bih, 0, sizeof(BITMAPINFOHEADER));
                                    bih->biSize = sizeof(BITMAPINFOHEADER);
                                    bih->biWidth = (LONG)w;
                                    bih->biHeight = (LONG)h; // Bottom-up positive height for universal app compatibility
                                    bih->biPlanes = 1;
                                    bih->biBitCount = 24;
                                    bih->biCompression = BI_RGB;
                                    bih->biSizeImage = imageSize;

                                    BYTE* dstPixels = pDib + sizeof(BITMAPINFOHEADER);
                                    for (UINT y = 0; y < h; ++y) {
                                        const BYTE* srcRow = (const BYTE*)bd.Scan0 + (INT)y * bd.Stride;
                                        BYTE* dstRow = dstPixels + (h - 1 - y) * dibRowStride;
                                        memcpy(dstRow, srcRow, (size_t)w * 3);
                                    }
                                    GlobalUnlock(hDib);

                                    if (OpenClipboard(m_hWndMain)) {
                                        EmptyClipboard();
                                        if (SetClipboardData(CF_DIB, hDib)) {
                                            clipboardOk = true;
                                        } else {
                                            GlobalFree(hDib);
                                        }
                                        CloseClipboard();
                                    } else {
                                        GlobalFree(hDib);
                                    }
                                } else {
                                    GlobalFree(hDib);
                                }
                            }
                            jpgDecoded.UnlockBits(&bd);
                        }
                    }
                }
                pStream->Release();
            }
        }
    }

    FPDFBitmap_Destroy(bmp);
    TrimWorkingSetMemory();

    std::wstring msg = (sel.size() == 1)
        ? (L"Copied Page " + std::to_wstring(primaryIdx + 1) + L" (image ready to paste)")
        : (L"Copied " + std::to_wstring(sel.size()) + L" pages (Page " + std::to_wstring(primaryIdx + 1) + L" image on clipboard)");
    ShowGhostPopup(msg);
}

void PDFApp::PastePages() {
    if (!HasDocument() || m_copiedPageSpecs.empty()) return;

    RecordStateBeforeEdit();
    InvalidatePageCache(-1);

    // Ensure scratch paste document exists in m_docStore
    FPDF_DOCUMENT pasteDoc = nullptr;
    if (m_pasteDocId > 0) {
        auto itP = m_docStore.find(m_pasteDocId);
        if (itP != m_docStore.end() && itP->second.doc) {
            pasteDoc = itP->second.doc;
        }
    }
    if (!pasteDoc) {
        pasteDoc = FPDF_CreateNewDocument();
        if (!pasteDoc) return;
        m_pasteDocId = ++m_nextDocId;
        m_docStore[m_pasteDocId] = { m_pasteDocId, L"", pasteDoc, 0 };
    }

    // Insert immediately after the currently selected page
    int insertIdx = m_activePageIndex + 1;
    if (!m_selectedPages.empty()) {
        insertIdx = *m_selectedPages.rbegin() + 1;
    }
    insertIdx = std::max(0, std::min((int)m_activePages.size(), insertIdx));

    std::vector<PageItem> newItems;
    newItems.reserve(m_copiedPageSpecs.size());

    for (const auto& spec : m_copiedPageSpecs) {
        PageItem newItem;
        newItem.id = ++m_nextPageId;
        newItem.baseRotation = spec.baseRotation;
        newItem.rotationDelta = spec.rotationDelta;
        newItem.widthPt = spec.widthPt;
        newItem.heightPt = spec.heightPt;
        newItem.annotations = spec.annotations;
        for (auto& a : newItem.annotations) {
            a.id = ++m_nextAnnotId;
        }

        if (spec.is_blank_page) {
            newItem.is_blank_page = true;
            newItem.source_file_id = 0;
            newItem.original_page_index = -1;
            newItems.push_back(std::move(newItem));
        } else {
            FPDF_DOCUMENT srcDoc = nullptr;
            auto itSrc = m_docStore.find(spec.source_file_id);
            if (itSrc != m_docStore.end() && itSrc->second.doc) {
                srcDoc = itSrc->second.doc;
            }
            if (!srcDoc) continue;

            int destIdx = FPDF_GetPageCount(pasteDoc);
            std::string pageRange = std::to_string(spec.original_page_index + 1);
            if (FPDF_ImportPages(pasteDoc, srcDoc, pageRange.c_str(), destIdx)) {
                m_docStore[m_pasteDocId].pageCount = FPDF_GetPageCount(pasteDoc);
                FPDF_PAGE pNew = FPDF_LoadPage(pasteDoc, destIdx);
                if (pNew) {
                    int baseRot = (spec.baseRotation >= 0) ? spec.baseRotation : FPDFPage_GetRotation(pNew);
                    if (baseRot < 0) baseRot = 0;
                    int targetRot = (baseRot + spec.rotationDelta + 4) % 4;
                    if (FPDFPage_GetRotation(pNew) != targetRot) {
                        FPDFPage_SetRotation(pNew, targetRot);
                    }
                    newItem.baseRotation = baseRot;
                    float realW = FPDF_GetPageWidthF(pNew);
                    float realH = FPDF_GetPageHeightF(pNew);
                    if (realW > 1.0f && realH > 1.0f) {
                        newItem.widthPt = (double)realW;
                        newItem.heightPt = (double)realH;
                    }
                    FPDF_ClosePage(pNew);
                }
                newItem.is_blank_page = false;
                newItem.source_file_id = m_pasteDocId;
                newItem.original_page_index = destIdx;
                newItems.push_back(std::move(newItem));
            }
        }
    }

    if (newItems.empty()) return;

    m_activePages.insert(m_activePages.begin() + insertIdx, newItems.begin(), newItems.end());
    m_selectedPages.clear();
    for (size_t k = 0; k < newItems.size(); ++k) {
        m_selectedPages.insert(insertIdx + (int)k);
    }
    m_activePageIndex = insertIdx;
    m_anchorPageIndex = insertIdx;
    m_isModified = (m_activePages != m_savedPages);

    UpdateLayoutFromActivePages();
    CommitStateAfterEdit();
    RefreshAllViews();
    if (m_hWndCanvas) {
        ContinuousCanvas::ScrollToPage(m_hWndCanvas, insertIdx);
    }
    if (m_hWndSidebar && m_sidebarVisible) {
        NavigationSidebar::ScrollToPage(m_hWndSidebar, insertIdx);
    }
    TrimWorkingSetMemory();
}

void PDFApp::ExportSelectedPagesToJpg() {
    if (!HasDocument() || m_selectedPages.empty()) {
        MessageBoxW(m_hWndMain, L"Please select at least 1 page to extract!", L"Notice", MB_OK | MB_ICONWARNING);
        return;
    }

    // 1. Resolve Downloads directory
    static const GUID GUID_FOLDERID_Downloads = { 0x374de290, 0x123f, 0x4565, { 0x91, 0x64, 0x39, 0xc4, 0x92, 0x5e, 0x46, 0x7b } };
    PWSTR pPath = NULL;
    std::wstring downloadsDir;
    if (SUCCEEDED(SHGetKnownFolderPath(GUID_FOLDERID_Downloads, 0, NULL, &pPath)) && pPath) {
        downloadsDir = pPath;
        CoTaskMemFree(pPath);
    } else {
        WCHAR profilePath[MAX_PATH];
        if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_PROFILE, NULL, 0, profilePath))) {
            downloadsDir = std::wstring(profilePath) + L"\\Downloads";
        } else {
            downloadsDir = L".";
        }
    }

    // 2. Prepare GDI+ JPEG encoder
    CLSID jpgClsid;
    if (GetEncoderClsid(L"image/jpeg", &jpgClsid) < 0) {
        MessageBoxW(m_hWndMain, L"Windows JPEG encoder was not found!", L"Error", MB_OK | MB_ICONERROR);
        return;
    }

    ULONG quality = 95;
    Gdiplus::EncoderParameters encoderParams;
    encoderParams.Count = 1;
    encoderParams.Parameter[0].Guid = Gdiplus::EncoderQuality;
    encoderParams.Parameter[0].Type = Gdiplus::EncoderParameterValueTypeLong;
    encoderParams.Parameter[0].NumberOfValues = 1;
    encoderParams.Parameter[0].Value = &quality;

    bool isSinglePage = (m_selectedPages.size() == 1);
    std::wstring targetFolder;
    std::wstring singleFilePath;

    if (isSinglePage) {
        int pageIdx = *m_selectedPages.begin();
        std::wstring defaultName = L"page " + std::to_wstring(pageIdx + 1) + L".jpg";

        OPENFILENAMEW ofn = { sizeof(OPENFILENAMEW) };
        WCHAR szFile[MAX_PATH] = { 0 };
        wcsncpy_s(szFile, defaultName.c_str(), _TRUNCATE);

        ofn.hwndOwner = m_hWndMain;
        ofn.lpstrFile = szFile;
        ofn.nMaxFile = MAX_PATH;
        ofn.lpstrFilter = L"JPEG Image (*.jpg;*.jpeg)\0*.jpg;*.jpeg\0All Files (*.*)\0*.*\0";
        ofn.nFilterIndex = 1;
        ofn.lpstrDefExt = L"jpg";
        ofn.lpstrInitialDir = downloadsDir.c_str();
        ofn.Flags = OFN_PATHMUSTEXIST | OFN_OVERWRITEPROMPT | OFN_NOCHANGEDIR | OFN_NOTESTFILECREATE;

        if (!GetSaveFileNameW(&ofn)) {
            return; // User cancelled
        }

        std::wstring chosenPath = szFile;
        if (chosenPath.length() < 4 || (chosenPath.substr(chosenPath.length() - 4) != L".jpg" && 
            (chosenPath.length() < 5 || chosenPath.substr(chosenPath.length() - 5) != L".jpeg"))) {
            chosenPath += L".jpg";
        }
        singleFilePath = chosenPath;
    } else {
        // Multiple pages: Create a dedicated separate folder in Downloads: "pdf_{format d-M-yyyy}_extracted"
        // If already exists, create next separate folder: "pdf_{format d-M-yyyy}_extracted (1)", "(2)", etc.
        auto now = std::chrono::system_clock::now();
        std::time_t tt = std::chrono::system_clock::to_time_t(now);
        std::tm tm;
        localtime_s(&tm, &tt);

        std::wstringstream dateSs;
        dateSs << tm.tm_mday << L"-" << (tm.tm_mon + 1) << L"-" << (tm.tm_year + 1900);
        std::wstring baseFolderName = L"pdf_" + dateSs.str() + L"_extracted";
        targetFolder = downloadsDir + L"\\" + baseFolderName;

        int folderCounter = 1;
        while (GetFileAttributesW(targetFolder.c_str()) != INVALID_FILE_ATTRIBUTES) {
            targetFolder = downloadsDir + L"\\" + baseFolderName + L" (" + std::to_wstring(folderCounter++) + L")";
        }
        CreateDirectoryW(targetFolder.c_str(), NULL);
    }

    int successCount = 0;
    for (int pageIdx : m_selectedPages) {
        if (pageIdx < 0 || pageIdx >= (int)m_activePages.size()) continue;

        const PageItem& item = m_activePages[pageIdx];
        double ptW = item.widthPt;
        double ptH = item.heightPt;

        // Render at 300 DPI for Full HD / standard A4 sharp resolution (2480 x 3508 pixels)
        int targetW = (int)(ptW * (300.0 / 72.0));
        int targetH = (int)(ptH * (300.0 / 72.0));

        FPDF_BITMAP bmp = FPDFBitmap_Create(targetW, targetH, 0);
        FPDFBitmap_FillRect(bmp, 0, 0, targetW, targetH, 0xFFFFFFFF);

        if (!item.is_blank_page) {
            auto itDoc = m_docStore.find(item.source_file_id);
            if (itDoc != m_docStore.end() && itDoc->second.doc) {
                FPDF_PAGE p = FPDF_LoadPage(itDoc->second.doc, item.original_page_index);
                if (p) {
                    EnsurePageRotation(p, item);
                    FPDF_RenderPageBitmap(bmp, p, 0, 0, targetW, targetH, 0, FPDF_ANNOT);
                    FPDF_ClosePage(p);
                }
            }
        }

        const void* buf = FPDFBitmap_GetBuffer(bmp);
        int stride = FPDFBitmap_GetStride(bmp);

        ApplyMultiplyHighlightsToPixelBuffer((BYTE*)buf, stride, 0, 0, targetW, targetH, targetW, targetH, item);

        Gdiplus::Bitmap gdiBmp(targetW, targetH, stride, PixelFormat32bppRGB, (BYTE*)buf);

        if (!item.annotations.empty()) {
            Gdiplus::Graphics g(&gdiBmp);
            g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
            RenderAnnotationsToGraphics(g, pageIdx, targetW, targetH, false);
        }

        // File naming
        std::wstring fullPath;
        if (isSinglePage) {
            fullPath = singleFilePath;
        } else {
            fullPath = targetFolder + L"\\page " + std::to_wstring(pageIdx + 1) + L".jpg";
        }

        Gdiplus::Status st = gdiBmp.Save(fullPath.c_str(), &jpgClsid, &encoderParams);
        if (st == Gdiplus::Ok) {
            successCount++;
        }

        FPDFBitmap_Destroy(bmp);
    }

    if (isSinglePage) {
        if (successCount > 0) {
            std::wstring fullPath = singleFilePath;
            size_t lastSlash = fullPath.find_last_of(L"\\/");
            std::wstring dirPath = (lastSlash != std::wstring::npos) ? fullPath.substr(0, lastSlash + 1) : fullPath;
            std::wstring fileName = (lastSlash != std::wstring::npos) ? fullPath.substr(lastSlash + 1) : fullPath;

            ShowGhostPopup(L"Successfully extracted 1 page to " + fileName, dirPath, true, L"Open directory", [fullPath]() {
                OpenInExplorer(fullPath, true);
            });
        }
    } else {
        if (successCount > 0) {
            std::wstring folder = targetFolder;
            ShowGhostPopup(L"Successfully extracted " + std::to_wstring(successCount) + L" pages", folder, true, L"Open directory", [folder]() {
                OpenInExplorer(folder, false);
            });
        }
    }
}

void PDFApp::ExportSelectedPagesToPdf() {
    if (!HasDocument() || m_selectedPages.empty()) {
        MessageBoxW(m_hWndMain, L"Please select at least 1 page to extract!", L"Notice", MB_OK | MB_ICONWARNING);
        return;
    }

    // 1. Determine default file name
    std::wstring baseDocName = L"document";
    if (!m_filePath.empty()) {
        size_t lastSlash = m_filePath.find_last_of(L"\\/");
        std::wstring fileName = (lastSlash != std::wstring::npos) ? m_filePath.substr(lastSlash + 1) : m_filePath;
        size_t lastDot = fileName.rfind(L'.');
        if (lastDot != std::wstring::npos) {
            baseDocName = fileName.substr(0, lastDot);
        } else {
            baseDocName = fileName;
        }
    }

    std::wstring defaultFileName;
    if (m_selectedPages.size() == 1) {
        int pageNum = (*m_selectedPages.begin()) + 1;
        defaultFileName = L"page" + std::to_wstring(pageNum) + L"_" + baseDocName + L".pdf";
    } else {
        defaultFileName = L"selected_" + baseDocName + L".pdf";
    }

    // 2. Open Save File dialog
    OPENFILENAMEW ofn = { sizeof(OPENFILENAMEW) };
    WCHAR szFile[MAX_PATH] = { 0 };
    wcsncpy_s(szFile, defaultFileName.c_str(), _TRUNCATE);

    ofn.hwndOwner = m_hWndMain;
    ofn.lpstrFile = szFile;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrFilter = L"PDF Files (*.pdf)\0*.pdf\0All Files (*.*)\0*.*\0";
    ofn.nFilterIndex = 1;
    ofn.lpstrDefExt = L"pdf";
    ofn.Flags = OFN_PATHMUSTEXIST | OFN_OVERWRITEPROMPT | OFN_NOCHANGEDIR | OFN_NOTESTFILECREATE;

    if (!GetSaveFileNameW(&ofn)) {
        return; // User cancelled
    }

    // Guard against overwriting actively open source files
    for (const auto& pair : m_docStore) {
        if (!pair.second.filePath.empty() && _wcsicmp(szFile, pair.second.filePath.c_str()) == 0) {
            MessageBoxW(m_hWndMain, L"Cannot overwrite the PDF file currently open in the application! Please choose a different file name.", L"Extract PDF", MB_OK | MB_ICONWARNING);
            return;
        }
    }

    // 3. Collect selected pages in display order
    std::vector<int> pagesToExport;
    for (int idx : m_selectedPages) {
        if (idx >= 0 && idx < (int)m_activePages.size()) {
            pagesToExport.push_back(idx);
        }
    }

    if (pagesToExport.empty()) return;

    // 4. Create new PDF document
    FPDF_DOCUMENT new_doc = FPDF_CreateNewDocument();
    if (!new_doc) {
        MessageBoxW(m_hWndMain, L"Failed to create new PDF document!", L"Extract PDF Error", MB_OK | MB_ICONERROR);
        return;
    }

    int destIndex = 0;
    for (int pageIdx : pagesToExport) {
        const PageItem& item = m_activePages[pageIdx];
        FPDF_PAGE p = NULL;
        if (item.is_blank_page) {
            p = FPDFPage_New(new_doc, destIndex, item.widthPt, item.heightPt);
        } else {
            auto itDoc = m_docStore.find(item.source_file_id);
            if (itDoc != m_docStore.end() && itDoc->second.doc) {
                int srcIdx = item.original_page_index;
                FPDF_ImportPagesByIndex(new_doc, itDoc->second.doc, &srcIdx, 1, destIndex);
                p = FPDF_LoadPage(new_doc, destIndex);
            } else {
                p = FPDFPage_New(new_doc, destIndex, item.widthPt, item.heightPt);
            }
        }

        if (p) {
            if (!item.is_blank_page && item.rotationDelta != 0) {
                int baseRot = FPDFPage_GetRotation(p);
                if (baseRot < 0) baseRot = 0;
                FPDFPage_SetRotation(p, (baseRot + item.rotationDelta) % 4);
            }
            WriteAnnotationsToPdfPage(p, item);
            FPDF_ClosePage(p);
        }
        destIndex++;
    }

    // 5. Streaming Disk Write directly to Win32 file handle
    HANDLE hFile = CreateFileW(szFile, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) {
        FPDF_CloseDocument(new_doc);
        MessageBoxW(m_hWndMain, L"Failed to create file for writing!", L"File Write Error", MB_OK | MB_ICONERROR);
        return;
    }

    StreamingFileWriter writer;
    writer.version = 1;
    writer.WriteBlock = WriteBlock;
    writer.hFile = hFile;

    FPDF_BOOL ok = FPDF_SaveWithVersion(new_doc, &writer, 0, 14);
    CloseHandle(hFile);
    FPDF_CloseDocument(new_doc);

    if (!ok) {
        DeleteFileW(szFile);
        MessageBoxW(m_hWndMain, L"An error occurred while writing the PDF file!", L"Export Error", MB_OK | MB_ICONERROR);
        return;
    }

    // Immediate memory trim to keep RAM minimal
    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);

    // 6. Notify user of success via custom dialog
    std::wstring fullPath = szFile;
    size_t lastSlash = fullPath.find_last_of(L"\\/");
    std::wstring dirPath = (lastSlash != std::wstring::npos) ? fullPath.substr(0, lastSlash + 1) : fullPath;
    std::wstring outFileName = (lastSlash != std::wstring::npos) ? fullPath.substr(lastSlash + 1) : fullPath;

    int count = (int)pagesToExport.size();
    std::wstring msg = L"Successfully extracted " + std::to_wstring(count) + L" pages to " + outFileName;

    ShowGhostPopup(msg, dirPath, true, L"Open directory", [fullPath]() {
        OpenInExplorer(fullPath, true);
    });
}

void PDFApp::SetZoom(float newZoom, bool updateSlider, int anchorX, int anchorY) {
    float clamped = std::max(0.25f, std::min(6.0f, newZoom));
    if (std::abs(clamped - m_zoom) < 0.0001f) {
        return;
    }
    float oldZoom = m_zoom;
    m_zoom = clamped;

    if (!m_isZooming) {
        InvalidatePageCache(-1);
    }

    if (updateSlider && m_hWndRibbon) {
        RibbonBar::SetZoomSlider(m_hWndRibbon, (int)(m_zoom * 100.0f));
    }

    if (m_hWndCanvas) {
        ContinuousCanvas::ApplyZoomWithAnchor(m_hWndCanvas, oldZoom, m_zoom, anchorX, anchorY);
    }
}

void PDFApp::ZoomFitWidth() {
    if (!m_hWndCanvas || m_pages.empty()) return;
    RECT rc;
    GetClientRect(m_hWndCanvas, &rc);
    int clientW = rc.right - rc.left;
    int availableW = std::max(100, clientW - 60);

    float fitZoom = (float)availableW / (float)m_pages[0].widthPt;
    SetZoom(fitZoom, true, -1, -1);
}

void PDFApp::GoToPage(int page1Based) {
    int total = GetPageCount();
    if (total <= 0) return;
    int target0 = std::max(0, std::min(total - 1, page1Based - 1));
    m_activePageIndex = target0;

    if (m_hWndCanvas) {
        ContinuousCanvas::ScrollToPage(m_hWndCanvas, target0);
    }
    if (m_hWndSidebar && m_sidebarVisible) {
        NavigationSidebar::ScrollToPage(m_hWndSidebar, target0);
    }
    RibbonBar::SetPageInfo(m_hWndRibbon, m_activePageIndex + 1, GetPageCount(), GetSelectedCount());
}

void PDFApp::PageUp() {
    if (!HasDocument() || m_pages.empty()) return;
    if (m_activePageIndex > 0) {
        int prev = m_activePageIndex - 1;
        SelectPageSingle(prev);
        GoToPage(prev + 1);
    }
}

void PDFApp::PageDown() {
    if (!HasDocument() || m_pages.empty()) return;
    if (m_activePageIndex < (int)m_pages.size() - 1) {
        int next = m_activePageIndex + 1;
        SelectPageSingle(next);
        GoToPage(next + 1);
    }
}

void PDFApp::ScrollCurrentPageTop() {
    if (!HasDocument() || m_pages.empty()) return;
    if (m_hWndCanvas) {
        ContinuousCanvas::ScrollToPageTop(m_hWndCanvas, m_activePageIndex);
    }
    if (m_hWndSidebar && m_sidebarVisible) {
        NavigationSidebar::ScrollToPage(m_hWndSidebar, m_activePageIndex);
    }
}

void PDFApp::ScrollCurrentPageBottom() {
    if (!HasDocument() || m_pages.empty()) return;
    if (m_hWndCanvas) {
        ContinuousCanvas::ScrollToPageBottom(m_hWndCanvas, m_activePageIndex);
    }
    if (m_hWndSidebar && m_sidebarVisible) {
        NavigationSidebar::ScrollToPage(m_hWndSidebar, m_activePageIndex);
    }
}

void PDFApp::ScrollByDelta(int deltaX, int deltaY) {
    if (!HasDocument() || m_pages.empty()) return;
    if (m_hWndCanvas) {
        ContinuousCanvas::ScrollByDelta(m_hWndCanvas, deltaX, deltaY);
    }
}

int PDFApp::FindPageAtY(int y) const {
    if (m_pages.empty()) return -1;
    if (y < m_pages[0].layoutTop) return 0;
    if (y > m_pages.back().layoutBottom) return (int)m_pages.size() - 1;

    int low = 0, high = (int)m_pages.size() - 1;
    while (low <= high) {
        int mid = low + (high - low) / 2;
        if (y < m_pages[mid].layoutTop) {
            high = mid - 1;
        } else if (y > m_pages[mid].layoutBottom) {
            low = mid + 1;
        } else {
            return mid;
        }
    }
    return std::max(0, std::min((int)m_pages.size() - 1, high >= 0 ? high : low));
}

void PDFApp::UpdateActivePageFromScroll(int scrollY, int viewportH) {
    if (!HasDocument() || m_pages.empty()) return;

    int center_y = scrollY + (viewportH / 2);
    int current_page = FindPageAtY(center_y);

    if (current_page < 0 || current_page >= (int)m_pages.size()) return;

    if (current_page != m_activePageIndex) {
        m_activePageIndex = current_page;
        m_selectedPages.clear();
        m_selectedPages.insert(m_activePageIndex);
        m_anchorPageIndex = m_activePageIndex;

        // Synchronize Ribbon
        if (m_hWndRibbon) {
            RibbonBar::SetPageInfo(m_hWndRibbon, m_activePageIndex + 1, GetPageCount(), 1);
        }

        // Synchronize Sidebar (blue highlight & auto-scroll to visible)
        if (m_hWndSidebar && m_sidebarVisible) {
            NavigationSidebar::ScrollToPage(m_hWndSidebar, m_activePageIndex);
            InvalidateRect(m_hWndSidebar, NULL, FALSE);
        }
    }
}

void PDFApp::PruneCache(int centerPageIdx) {
    if (!HasDocument()) return;

    // Requirement 3: When zoom > 150%, strictly ONLY keep the single page currently visible in viewport (maxDist = 0)
    int maxDist = (m_zoom > 1.5f) ? 0 : 1;

    for (auto it = m_d2dPageCache.begin(); it != m_d2dPageCache.end(); ) {
        if (std::abs(it->first - centerPageIdx) > maxDist || (m_zoom > 1.5f && !m_isZooming)) {
            if (it->second.pBitmap) {
                it->second.pBitmap->Release();
            }
            it = m_d2dPageCache.erase(it);
        } else {
            ++it;
        }
    }

    for (auto it = m_d2dTileCache.begin(); it != m_d2dTileCache.end(); ) {
        if (std::abs(it->first - centerPageIdx) > 1 || m_zoom <= 1.5f) {
            if (it->second.pBitmap) {
                it->second.pBitmap->Release();
            }
            it = m_d2dTileCache.erase(it);
        } else {
            ++it;
        }
    }

    for (auto it = m_basePageCache.begin(); it != m_basePageCache.end(); ) {
        if (std::abs(it->first - centerPageIdx) > maxDist || m_zoom > 1.5f) {
            if (it->second.hBitmap) {
                DeleteObject(it->second.hBitmap);
            }
            it = m_basePageCache.erase(it);
        } else {
            ++it;
        }
    }

    for (auto it = m_annotOverlayCache.begin(); it != m_annotOverlayCache.end(); ) {
        if (std::abs(it->first - centerPageIdx) > maxDist || m_zoom > 1.5f) {
            if (it->second.hBitmap) {
                DeleteObject(it->second.hBitmap);
            }
            it = m_annotOverlayCache.erase(it);
        } else {
            ++it;
        }
    }
}

void PDFApp::TrimWorkingSetMemory() {
    if (!HasDocument()) return;

    // 1. Prune page texture caches (at zoom > 150%, only keeps the single visible page)
    PruneCache(m_activePageIndex);

    // 2. If zoom > 150%, completely discard any GDI base and annotation overlay caches
    if (m_zoom > 1.5f) {
        InvalidateBasePageCache(-1);
        InvalidateAnnotCache(-1);
    }

    // 3. Compact default process heap to coalesce free blocks
    HANDLE hHeap = GetProcessHeap();
    if (hHeap) {
        HeapCompact(hHeap, 0);
    }

    // 4. Force Windows Memory Manager to trim working set back to physical RAM baseline (< 20MB - 30MB)
    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
}

void PDFApp::SetTool(ToolMode tool) {
    m_tool = tool;
    RibbonBar::UpdateUI(m_hWndRibbon);
}

void PDFApp::SelectPageSingle(int pageIdx) {
    m_selectedPages.clear();
    if (pageIdx >= 0 && pageIdx < GetPageCount()) {
        m_selectedPages.insert(pageIdx);
        m_anchorPageIndex = pageIdx;
        m_activePageIndex = pageIdx;
    }
    RefreshAllViews();
}

void PDFApp::SelectPageToggle(int pageIdx) {
    if (pageIdx >= 0 && pageIdx < GetPageCount()) {
        if (m_selectedPages.count(pageIdx)) {
            m_selectedPages.erase(pageIdx);
        } else {
            m_selectedPages.insert(pageIdx);
        }
        m_anchorPageIndex = pageIdx;
        m_activePageIndex = pageIdx;
    }
    RefreshAllViews();
}

void PDFApp::SelectPageRange(int pageIdx) {
    if (pageIdx < 0 || pageIdx >= GetPageCount()) return;
    int start = std::min(m_anchorPageIndex, pageIdx);
    int end = std::max(m_anchorPageIndex, pageIdx);
    m_selectedPages.clear();
    for (int i = start; i <= end; ++i) {
        m_selectedPages.insert(i);
    }
    m_activePageIndex = pageIdx;
    RefreshAllViews();
}

void PDFApp::SelectAllPages() {
    m_selectedPages.clear();
    for (int i = 0; i < GetPageCount(); ++i) {
        m_selectedPages.insert(i);
    }
    RefreshAllViews();
}

bool PDFApp::IsPageSelected(int pageIdx) const {
    return m_selectedPages.count(pageIdx) > 0;
}

int PDFApp::GetMaxSidebarWidth() const {
    if (!m_hWndMain || !IsWindow(m_hWndMain)) return 460;
    RECT rc;
    GetClientRect(m_hWndMain, &rc);
    int clientW = rc.right - rc.left;
    int clientH = rc.bottom - rc.top;
    int ribbonH = RibbonBar::GetHeight(m_ribbonCollapsed);
    int bodyH = std::max(300, clientH - ribbonH);
    // Max width renders ~1.5 pages vertically at reasonable resolution on the current screen
    int targetThumbH = std::max(198, (int)std::round((double)bodyH / 1.5) - 38);
    int targetThumbW = (int)std::round((double)targetThumbH * (160.0 / 198.0));
    int byHeight = (int)std::round(((double)(targetThumbW - 40) * (156.0 / 120.0)) + 64.0);
    int byWidth = std::max(260, clientW - 260);
    return std::max(260, std::min(byWidth, byHeight));
}

void PDFApp::SetSidebarWidth(int width) {
    int minW = GetMinSidebarWidth();
    int maxW = GetMaxSidebarWidth();
    int clamped = std::max(minW, std::min(maxW, width));
    if (clamped == m_sidebarWidth) return;
    m_sidebarWidth = clamped;
    SessionHistory::Instance().SetSidebarWidth(clamped);

    if (m_hWndMain && IsWindow(m_hWndMain)) {
        RECT rc;
        GetClientRect(m_hWndMain, &rc);
        SendMessageW(m_hWndMain, WM_SIZE, 0, MAKELPARAM(rc.right - rc.left, rc.bottom - rc.top));
    }
}

void PDFApp::ToggleSidebar() {
    m_sidebarVisible = !m_sidebarVisible;
    ShowWindow(m_hWndSidebar, m_sidebarVisible ? SW_SHOW : SW_HIDE);

    // Trigger main window resize to reposition canvas
    RECT rc;
    GetClientRect(m_hWndMain, &rc);
    SendMessageW(m_hWndMain, WM_SIZE, 0, MAKELPARAM(rc.right - rc.left, rc.bottom - rc.top));
}

void PDFApp::ToggleRibbon() {
    m_ribbonCollapsed = !m_ribbonCollapsed;
    RibbonBar::UpdateUI(m_hWndRibbon);

    RECT rc;
    GetClientRect(m_hWndMain, &rc);
    SendMessageW(m_hWndMain, WM_SIZE, 0, MAKELPARAM(rc.right - rc.left, rc.bottom - rc.top));
}

void PDFApp::PreloadPageCache(int pageIdx) {
    if (m_isZooming) return; // Don't preload during active zoom gestures
    if (m_zoom > 1.5f) return; // Requirement 3: Strictly NO preloading adjacent pages when zoom > 150%!
    if (!HasDocument() || pageIdx < 0 || pageIdx >= (int)m_activePages.size()) return;
    if (pageIdx >= (int)m_pages.size()) return;

    // Strict Throttling: Abort immediately if page is not adjacent to current active page
    if (std::abs(pageIdx - m_activePageIndex) > 1) return;

    const PageInfo& p = m_pages[pageIdx];
    int destW = p.displayW;
    int destH = p.displayH;
    if (destW <= 0 || destH <= 0) return;

    ID2D1HwndRenderTarget* pRT = ContinuousCanvas::GetRenderTarget();
    if (pRT) {
        GetPageD2DBitmap(pRT, pageIdx, destW, destH);
    }
}

ID2D1Bitmap* PDFApp::GetPageD2DBitmap(ID2D1RenderTarget* pRT, int pageIdx, int destW, int destH) {
    if (!pRT || !HasDocument() || pageIdx < 0 || pageIdx >= (int)m_activePages.size()) return nullptr;
    if (destW <= 0 || destH <= 0) return nullptr;

    const PageItem& item = m_activePages[pageIdx];

    // Check VRAM GPU Texture Cache
    auto it = m_d2dPageCache.find(pageIdx);
    if (it != m_d2dPageCache.end() && it->second.pBitmap) {
        if (it->second.width == destW && it->second.height == destH) {
            return it->second.pBitmap; // Exact match
        } else if (m_isZooming) {
            return it->second.pBitmap; // Instant GPU Bilinear Scaling
        }
    }

    if (m_isZooming) {
        // While zooming, NEVER invoke PDFium decoding to guarantee CPU < 1%
        return (it != m_d2dPageCache.end()) ? it->second.pBitmap : nullptr;
    }

    // Cache Miss (idle): Decode page from PDFium and upload directly to VRAM
    if (item.is_blank_page) {
        D2D1_SIZE_U size = D2D1::SizeU(destW, destH);
        D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE)
        );
        std::vector<uint32_t> whitePixels((size_t)destW * destH, 0xFFFFFFFF);
        ApplyMultiplyHighlightsToPixelBuffer((BYTE*)whitePixels.data(), destW * 4, 0, 0, destW, destH, destW, destH, item);
        ID2D1Bitmap* pBitmap = nullptr;
        HRESULT hr = pRT->CreateBitmap(size, whitePixels.data(), destW * 4, props, &pBitmap);
        if (SUCCEEDED(hr) && pBitmap) {
            if (it != m_d2dPageCache.end() && it->second.pBitmap) {
                it->second.pBitmap->Release();
            }
            m_d2dPageCache[pageIdx] = { pBitmap, destW, destH, m_zoom };
            return pBitmap;
        }
        return nullptr;
    }

    FPDF_DOCUMENT doc = nullptr;
    auto itDoc = m_docStore.find(item.source_file_id);
    if (itDoc != m_docStore.end() && itDoc->second.doc) {
        doc = itDoc->second.doc;
    } else if (!m_docStore.empty()) {
        doc = m_docStore.begin()->second.doc;
    }
    if (!doc) return nullptr;

    int pageCount = FPDF_GetPageCount(doc);
    int safeIdx = std::max(0, std::min(pageCount - 1, item.original_page_index));
    FPDF_PAGE p = FPDF_LoadPage(doc, safeIdx);
    if (!p) return nullptr;

    EnsurePageRotation(p, item);

    // Update real page size if needed
    double realW = (double)FPDF_GetPageWidthF(p);
    double realH = (double)FPDF_GetPageHeightF(p);
    if (std::abs(realW - item.widthPt) > 1.0 || std::abs(realH - item.heightPt) > 1.0) {
        PageItem& nonConstItem = m_activePages[pageIdx];
        nonConstItem.widthPt = realW;
        nonConstItem.heightPt = realH;
        if (pageIdx < (int)m_pages.size()) {
            m_pages[pageIdx].widthPt = realW;
            m_pages[pageIdx].heightPt = realH;
        }
    }

    FPDF_BITMAP fpdfBmp = FPDFBitmap_Create(destW, destH, 0);
    FPDFBitmap_FillRect(fpdfBmp, 0, 0, destW, destH, 0xFFFFFFFF);
    FPDF_RenderPageBitmap(fpdfBmp, p, 0, 0, destW, destH, 0, FPDF_ANNOT);

    const void* buffer = FPDFBitmap_GetBuffer(fpdfBmp);
    int stride = FPDFBitmap_GetStride(fpdfBmp);

    // True Multiply blending directly on rendered viewport bitmap pixels for text highlights
    ApplyMultiplyHighlightsToPixelBuffer((BYTE*)buffer, stride, 0, 0, destW, destH, destW, destH, item);

    // Direct2D GPU Texture Upload
    D2D1_SIZE_U size = D2D1::SizeU(destW, destH);
    D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE)
    );

    ID2D1Bitmap* pBitmap = nullptr;
    HRESULT hr = pRT->CreateBitmap(size, buffer, stride, props, &pBitmap);

    FPDFBitmap_Destroy(fpdfBmp);
    FPDF_ClosePage(p);

    if (SUCCEEDED(hr) && pBitmap) {
        if (it != m_d2dPageCache.end() && it->second.pBitmap) {
            it->second.pBitmap->Release();
        }
        m_d2dPageCache[pageIdx] = { pBitmap, destW, destH, m_zoom };
        return pBitmap;
    }
    return nullptr;
}

ID2D1Bitmap* PDFApp::GetPageD2DTile(ID2D1RenderTarget* pRT, int pageIdx, int fullW, int fullH,
    int reqX, int reqY, int reqW, int reqH, int& outTileX, int& outTileY, int& outTileW, int& outTileH) {
    if (!pRT || !HasDocument() || pageIdx < 0 || pageIdx >= (int)m_activePages.size()) return nullptr;
    if (fullW <= 0 || fullH <= 0 || reqW <= 0 || reqH <= 0) return nullptr;

    auto it = m_d2dTileCache.find(pageIdx);
    if (it != m_d2dTileCache.end() && it->second.pBitmap) {
        const auto& t = it->second;
        if (m_isZooming) {
            outTileX = t.tileX;
            outTileY = t.tileY;
            outTileW = t.tileW;
            outTileH = t.tileH;
            return t.pBitmap;
        }
        if (t.fullW == fullW && t.fullH == fullH &&
            reqX >= t.tileX && reqY >= t.tileY &&
            (reqX + reqW) <= (t.tileX + t.tileW) &&
            (reqY + reqH) <= (t.tileY + t.tileH)) {
            outTileX = t.tileX;
            outTileY = t.tileY;
            outTileW = t.tileW;
            outTileH = t.tileH;
            return t.pBitmap;
        }
    }

    if (m_isZooming) {
        return nullptr;
    }

    // Large overscan margin (320px) around visible viewport so scrolling/panning at high zoom
    // hits the cached GPU bitmap smoothly without CPU re-rendering on every wheel tick
    const int PAD = 320;
    int tileX = std::max(0, reqX - PAD);
    int tileY = std::max(0, reqY - PAD);
    int tileRight = std::min(fullW, reqX + reqW + PAD);
    int tileBottom = std::min(fullH, reqY + reqH + PAD);
    int tileW = std::max(1, tileRight - tileX);
    int tileH = std::max(1, tileBottom - tileY);

    const PageItem& item = m_activePages[pageIdx];
    D2D1_SIZE_U size = D2D1::SizeU(tileW, tileH);
    D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE)
    );

    if (item.is_blank_page) {
        std::vector<uint32_t> whitePixels((size_t)tileW * tileH, 0xFFFFFFFF);
        ApplyMultiplyHighlightsToPixelBuffer((BYTE*)whitePixels.data(), tileW * 4, tileX, tileY, tileW, tileH, fullW, fullH, item);
        ID2D1Bitmap* pBitmap = nullptr;
        if (SUCCEEDED(pRT->CreateBitmap(size, whitePixels.data(), tileW * 4, props, &pBitmap)) && pBitmap) {
            if (it != m_d2dTileCache.end() && it->second.pBitmap) {
                it->second.pBitmap->Release();
            }
            m_d2dTileCache[pageIdx] = { pBitmap, tileX, tileY, tileW, tileH, fullW, fullH, m_zoom };
            outTileX = tileX; outTileY = tileY; outTileW = tileW; outTileH = tileH;
            return pBitmap;
        }
        return nullptr;
    }

    FPDF_DOCUMENT doc = nullptr;
    auto itDoc = m_docStore.find(item.source_file_id);
    if (itDoc != m_docStore.end() && itDoc->second.doc) {
        doc = itDoc->second.doc;
    } else if (!m_docStore.empty()) {
        doc = m_docStore.begin()->second.doc;
    }
    if (!doc) return nullptr;

    int pageCount = FPDF_GetPageCount(doc);
    int safeIdx = std::max(0, std::min(pageCount - 1, item.original_page_index));
    FPDF_PAGE p = FPDF_LoadPage(doc, safeIdx);
    if (!p) return nullptr;

    EnsurePageRotation(p, item);

    float realW = FPDF_GetPageWidthF(p);
    float realH = FPDF_GetPageHeightF(p);
    if (realW <= 1.0f) realW = (float)item.widthPt;
    if (realH <= 1.0f) realH = (float)item.heightPt;

    FPDF_BITMAP fpdfBmp = FPDFBitmap_Create(tileW, tileH, 0);
    if (!fpdfBmp) {
        FPDF_ClosePage(p);
        return nullptr;
    }
    FPDFBitmap_FillRect(fpdfBmp, 0, 0, tileW, tileH, 0xFFFFFFFF);

    float sx = (float)fullW / realW;
    float sy = (float)fullH / realH;
    FS_MATRIX mat = { sx, 0.0f, 0.0f, sy, (float)(-tileX), (float)(-tileY) };
    FS_RECTF clip = { 0.0f, 0.0f, (float)tileW, (float)tileH };
    FPDF_RenderPageBitmapWithMatrix(fpdfBmp, p, &mat, &clip, FPDF_ANNOT);

    const void* buffer = FPDFBitmap_GetBuffer(fpdfBmp);
    int stride = FPDFBitmap_GetStride(fpdfBmp);

    // True Multiply blending directly on viewport-clipped tile bitmap pixels
    ApplyMultiplyHighlightsToPixelBuffer((BYTE*)buffer, stride, tileX, tileY, tileW, tileH, fullW, fullH, item);

    ID2D1Bitmap* pBitmap = nullptr;
    HRESULT hr = pRT->CreateBitmap(size, buffer, stride, props, &pBitmap);

    FPDFBitmap_Destroy(fpdfBmp);
    FPDF_ClosePage(p);

    if (SUCCEEDED(hr) && pBitmap) {
        if (it != m_d2dTileCache.end() && it->second.pBitmap) {
            it->second.pBitmap->Release();
        }
        m_d2dTileCache[pageIdx] = { pBitmap, tileX, tileY, tileW, tileH, fullW, fullH, m_zoom };
        outTileX = tileX; outTileY = tileY; outTileW = tileW; outTileH = tileH;
        return pBitmap;
    }
    return nullptr;
}

void PDFApp::RenderAnnotationsToD2D(ID2D1RenderTarget* pRT, int pageIdx, float destX, float destY, float destW, float destH) {
    if (!pRT || pageIdx < 0 || pageIdx >= (int)m_activePages.size()) return;
    const PageItem& item = m_activePages[pageIdx];
    if (item.annotations.empty()) return;

    double ptW = item.widthPt;
    double ptH = item.heightPt;
    if (ptW <= 0.0 || ptH <= 0.0 || destW <= 0.0f || destH <= 0.0f) return;

    float scaleX = destW / (float)ptW;
    float scaleY = destH / (float)ptH;

    ID2D1SolidColorBrush* pBrush = nullptr;
    pRT->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::Black), &pBrush);
    if (!pBrush) return;

    ID2D1Factory* pFactory = nullptr;
    pRT->GetFactory(&pFactory);
    ID2D1StrokeStyle* pStrokeStyle = nullptr;
    if (pFactory) {
        D2D1_STROKE_STYLE_PROPERTIES strokeProps = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND,
            D2D1_CAP_STYLE_ROUND,
            D2D1_CAP_STYLE_ROUND,
            D2D1_LINE_JOIN_ROUND
        );
        pFactory->CreateStrokeStyle(strokeProps, NULL, 0, &pStrokeStyle);
    }

    for (const auto& a : item.annotations) {
        if (!a.is_active) continue;

        D2D1_COLOR_F color = D2D1::ColorF(
            GetRValue(a.color) / 255.0f,
            GetGValue(a.color) / 255.0f,
            GetBValue(a.color) / 255.0f,
            a.opacity
        );
        pBrush->SetColor(color);

        if (a.type == ANNOT_HIGHLIGHT) {
            // Text/Rect highlights are rendered directly via true Multiply blend on the page pixel buffer
            continue;
        } else if (a.type == ANNOT_HIGHLIGHT_POLYGON && a.points.size() >= 3) {
            if (pFactory) {
                ID2D1PathGeometry* pPath = nullptr;
                HRESULT hr = pFactory->CreatePathGeometry(&pPath);
                if (SUCCEEDED(hr) && pPath) {
                    ID2D1GeometrySink* pSink = nullptr;
                    hr = pPath->Open(&pSink);
                    if (SUCCEEDED(hr) && pSink) {
                        pSink->SetFillMode(D2D1_FILL_MODE_WINDING);
                        float startX = destX + a.points[0].x * scaleX;
                        float startY = destY + (float)(ptH - a.points[0].y) * scaleY;
                        pSink->BeginFigure(D2D1::Point2F(startX, startY), D2D1_FIGURE_BEGIN_FILLED);
                        for (size_t k = 1; k < a.points.size(); ++k) {
                            float px = destX + a.points[k].x * scaleX;
                            float py = destY + (float)(ptH - a.points[k].y) * scaleY;
                            pSink->AddLine(D2D1::Point2F(px, py));
                        }
                        pSink->EndFigure(D2D1_FIGURE_END_CLOSED);
                        pSink->Close();
                        pSink->Release();

                        pRT->FillGeometry(pPath, pBrush);
                    }
                    pPath->Release();
                }
            }
        } else if (a.type == ANNOT_INK && a.points.size() > 1) {
            float penW = a.strokeWidth * scaleX;
            if (penW < 1.0f) penW = 1.0f;

            if (pFactory) {
                ID2D1PathGeometry* pPath = nullptr;
                HRESULT hr = pFactory->CreatePathGeometry(&pPath);
                if (SUCCEEDED(hr) && pPath) {
                    ID2D1GeometrySink* pSink = nullptr;
                    hr = pPath->Open(&pSink);
                    if (SUCCEEDED(hr) && pSink) {
                        float startX = destX + a.points[0].x * scaleX;
                        float startY = destY + (float)(ptH - a.points[0].y) * scaleY;
                        pSink->BeginFigure(D2D1::Point2F(startX, startY), D2D1_FIGURE_BEGIN_HOLLOW);
                        for (size_t k = 1; k < a.points.size(); ++k) {
                            float px = destX + a.points[k].x * scaleX;
                            float py = destY + (float)(ptH - a.points[k].y) * scaleY;
                            pSink->AddLine(D2D1::Point2F(px, py));
                        }
                        pSink->EndFigure(D2D1_FIGURE_END_OPEN);
                        pSink->Close();
                        pSink->Release();

                        pRT->DrawGeometry(pPath, pBrush, penW, pStrokeStyle);
                    }
                    pPath->Release();
                }
            }
        }
    }

    if (pStrokeStyle) pStrokeStyle->Release();
    if (pFactory) pFactory->Release();
    if (pBrush) pBrush->Release();
}

void PDFApp::RenderAnnotationsToGraphics(Gdiplus::Graphics& g, int pageIdx, int destW, int destH, bool includeHighlights) {
    if (pageIdx < 0 || pageIdx >= (int)m_activePages.size()) return;
    const PageItem& item = m_activePages[pageIdx];
    if (item.annotations.empty()) return;

    double ptW = item.widthPt;
    double ptH = item.heightPt;
    if (ptW <= 0.0 || ptH <= 0.0 || destW <= 0 || destH <= 0) return;

    double scaleX = (double)destW / ptW;
    double scaleY = (double)destH / ptH;

    for (const auto& a : item.annotations) {
        if (!a.is_active) continue;

        if (a.type == ANNOT_HIGHLIGHT) {
            if (!includeHighlights) continue;
            BYTE alpha = (BYTE)std::clamp((int)(a.opacity * 255.0f), 10, 255);
            COLORREF c = (a.color != 0) ? a.color : RGB(255, 235, 59);
            Gdiplus::SolidBrush hlBrush(Gdiplus::Color(alpha, GetRValue(c), GetGValue(c), GetBValue(c)));
            if (!a.rects.empty()) {
                for (const auto& rc : a.rects) {
                    float x1 = (float)(rc.left * scaleX);
                    float x2 = (float)(rc.right * scaleX);
                    float yTop = (float)((ptH - rc.top) * scaleY);
                    float yBottom = (float)((ptH - rc.bottom) * scaleY);
                    g.FillRectangle(&hlBrush, std::min(x1, x2), std::min(yTop, yBottom), std::abs(x2 - x1), std::abs(yBottom - yTop));
                }
            } else {
                float x1 = (float)(a.rectX1 * scaleX);
                float x2 = (float)(a.rectX2 * scaleX);
                float yTop = (float)((ptH - a.rectY2) * scaleY);
                float yBottom = (float)((ptH - a.rectY1) * scaleY);
                g.FillRectangle(&hlBrush, std::min(x1, x2), std::min(yTop, yBottom), std::abs(x2 - x1), std::abs(yBottom - yTop));
            }
        } else if (a.type == ANNOT_HIGHLIGHT_POLYGON && a.points.size() >= 3) {
            BYTE alpha = (BYTE)std::clamp((int)(a.opacity * 255.0f), 10, 255);
            COLORREF c = (a.color != 0) ? a.color : RGB(255, 235, 59);
            Gdiplus::SolidBrush hlBrush(Gdiplus::Color(alpha, GetRValue(c), GetGValue(c), GetBValue(c)));
            std::vector<Gdiplus::PointF> pts;
            pts.reserve(a.points.size());
            for (const auto& pt : a.points) {
                pts.push_back(Gdiplus::PointF((float)(pt.x * scaleX), (float)((ptH - pt.y) * scaleY)));
            }
            g.FillPolygon(&hlBrush, pts.data(), (INT)pts.size(), Gdiplus::FillModeWinding);
        } else if (a.type == ANNOT_INK && a.points.size() > 1) {
            float penW = (float)(a.strokeWidth * scaleX);
            if (penW < 1.0f) penW = 1.0f;

            BYTE alpha = (BYTE)std::clamp((int)(a.opacity * 255.0f), 10, 255);
            COLORREF c = (a.color != 0) ? a.color : RGB(220, 38, 38);
            Gdiplus::Pen inkPen(Gdiplus::Color(alpha, GetRValue(c), GetGValue(c), GetBValue(c)), penW);
            inkPen.SetStartCap(Gdiplus::LineCapRound);
            inkPen.SetEndCap(Gdiplus::LineCapRound);
            inkPen.SetLineJoin(Gdiplus::LineJoinRound);

            Gdiplus::GraphicsPath path;
            for (size_t k = 0; k < a.points.size() - 1; ++k) {
                float sx1 = (float)(a.points[k].x * scaleX);
                float sy1 = (float)((ptH - a.points[k].y) * scaleY);
                float sx2 = (float)(a.points[k + 1].x * scaleX);
                float sy2 = (float)((ptH - a.points[k + 1].y) * scaleY);
                path.AddLine(sx1, sy1, sx2, sy2);
            }
            g.DrawPath(&inkPen, &path);
        }
    }
}

void PDFApp::RenderAnnotationsToDC(HDC hdc, int pageIdx, int destX, int destY, int destW, int destH, bool includeHighlights) {
    if (pageIdx < 0 || pageIdx >= (int)m_activePages.size()) return;
    const PageItem& item = m_activePages[pageIdx];
    if (item.annotations.empty()) return;

    Gdiplus::Graphics g(hdc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.TranslateTransform((float)destX, (float)destY);
    RenderAnnotationsToGraphics(g, pageIdx, destW, destH, includeHighlights);
}

void PDFApp::RenderPageToDC(HDC hdc, int pageIdx, int destX, int destY, int destW, int destH, bool forPrinting) {
    if (!HasDocument() || pageIdx < 0 || pageIdx >= (int)m_activePages.size()) return;

    const PageItem& item = m_activePages[pageIdx];

    if (forPrinting) {
        if (item.is_blank_page) {
            RECT rc = { destX, destY, destX + destW, destY + destH };
            HBRUSH hWhite = (HBRUSH)GetStockObject(WHITE_BRUSH);
            FillRect(hdc, &rc, hWhite);
            RenderAnnotationsToDC(hdc, pageIdx, destX, destY, destW, destH);
            return;
        }

        FPDF_DOCUMENT doc = NULL;
        auto itDoc = m_docStore.find(item.source_file_id);
        if (itDoc != m_docStore.end() && itDoc->second.doc) {
            doc = itDoc->second.doc;
        } else if (!m_docStore.empty()) {
            doc = m_docStore.begin()->second.doc;
        }
        if (doc) {
            int pageCount = FPDF_GetPageCount(doc);
            int safeIdx = std::max(0, std::min(pageCount - 1, item.original_page_index));
            FPDF_PAGE p = FPDF_LoadPage(doc, safeIdx);
            if (p) {
                EnsurePageRotation(p, item);
                FPDF_RenderPage(hdc, p, destX, destY, destW, destH, 0, FPDF_PRINTING | FPDF_ANNOT);
                FPDF_ClosePage(p);
            }
        }
        RenderAnnotationsToDC(hdc, pageIdx, destX, destY, destW, destH);
        return;
    }

    // =========================================================================
    // LAYER 1: BASE PDF SURFACE (Cached Bitmap without baked annotations)
    // =========================================================================
    bool baseRendered = false;
    auto itBase = m_basePageCache.find(pageIdx);
    if (itBase != m_basePageCache.end() && itBase->second.hBitmap) {
        if (itBase->second.width == destW && itBase->second.height == destH) {
            // Exact resolution match: 1:1 instant BitBlt (< 0.2ms)
            HDC memDC = CreateCompatibleDC(hdc);
            HBITMAP oldBmp = (HBITMAP)SelectObject(memDC, itBase->second.hBitmap);
            BitBlt(hdc, destX, destY, destW, destH, memDC, 0, 0, SRCCOPY);
            SelectObject(memDC, oldBmp);
            DeleteDC(memDC);
            baseRendered = true;
        } else if (m_isZooming) {
            // INSTANT 60 FPS GPU/GDI BITMAP SCALING (StretchBlt with HALFTONE mode)
            HDC memDC = CreateCompatibleDC(hdc);
            HBITMAP oldBmp = (HBITMAP)SelectObject(memDC, itBase->second.hBitmap);
            int oldMode = SetStretchBltMode(hdc, HALFTONE);
            SetBrushOrgEx(hdc, 0, 0, NULL);
            StretchBlt(hdc, destX, destY, destW, destH, memDC, 0, 0, itBase->second.width, itBase->second.height, SRCCOPY);
            SetStretchBltMode(hdc, oldMode);
            SelectObject(memDC, oldBmp);
            DeleteDC(memDC);
            baseRendered = true;
        }
    }

    if (!baseRendered) {
        if (m_isZooming) {
            // While actively zooming, NEVER invoke PDFium decoding to guarantee CPU < 2%
            RECT rc = { destX, destY, destX + destW, destY + destH };
            FillRect(hdc, &rc, (HBRUSH)GetStockObject(WHITE_BRUSH));
            baseRendered = true;
        } else {
            // Cache Miss: Decode clean base page into Base Page Cache (Layer 1)
            HDC cacheDC = CreateCompatibleDC(hdc);
            HBITMAP hBaseBmp = CreateCompatibleBitmap(hdc, destW, destH);
            HBITMAP oldBaseBmp = (HBITMAP)SelectObject(cacheDC, hBaseBmp);

            if (item.is_blank_page) {
                RECT rc = { 0, 0, destW, destH };
                FillRect(cacheDC, &rc, (HBRUSH)GetStockObject(WHITE_BRUSH));
            } else {
                FPDF_DOCUMENT doc = NULL;
                auto itDoc = m_docStore.find(item.source_file_id);
                if (itDoc != m_docStore.end() && itDoc->second.doc) {
                    doc = itDoc->second.doc;
                } else if (!m_docStore.empty()) {
                    doc = m_docStore.begin()->second.doc;
                }

                if (!doc) {
                    RECT rc = { 0, 0, destW, destH };
                    FillRect(cacheDC, &rc, (HBRUSH)GetStockObject(WHITE_BRUSH));
                } else {
                    int pageCount = FPDF_GetPageCount(doc);
                    int safeIdx = std::max(0, std::min(pageCount - 1, item.original_page_index));
                    FPDF_PAGE p = FPDF_LoadPage(doc, safeIdx);
                    if (!p) {
                        RECT rc = { 0, 0, destW, destH };
                        FillRect(cacheDC, &rc, (HBRUSH)GetStockObject(WHITE_BRUSH));
                    } else {
                        // On-demand lazy page metric update
                        double realW = FPDF_GetPageWidth(p);
                        double realH = FPDF_GetPageHeight(p);
                        if (std::abs(realW - item.widthPt) > 1.0 || std::abs(realH - item.heightPt) > 1.0) {
                            PageItem& nonConstItem = m_activePages[pageIdx];
                            nonConstItem.widthPt = realW;
                            nonConstItem.heightPt = realH;
                            if (pageIdx < (int)m_pages.size()) {
                                m_pages[pageIdx].widthPt = realW;
                                m_pages[pageIdx].heightPt = realH;
                            }
                        }

                        FPDF_BITMAP bmp = FPDFBitmap_Create(destW, destH, 0);
                        FPDFBitmap_FillRect(bmp, 0, 0, destW, destH, 0xFFFFFFFF);
                        EnsurePageRotation(p, item);
                        FPDF_RenderPageBitmap(bmp, p, 0, 0, destW, destH, 0, FPDF_ANNOT);

                        const void* buffer = FPDFBitmap_GetBuffer(bmp);
                        int bmpStride = FPDFBitmap_GetStride(bmp);
                        ApplyMultiplyHighlightsToPixelBuffer((BYTE*)buffer, bmpStride, 0, 0, destW, destH, destW, destH, item);

                        BITMAPINFO bmi = { 0 };
                        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                        bmi.bmiHeader.biWidth = destW;
                        bmi.bmiHeader.biHeight = -destH; // Top-down DIB
                        bmi.bmiHeader.biPlanes = 1;
                        bmi.bmiHeader.biBitCount = 32;
                        bmi.bmiHeader.biCompression = BI_RGB;

                        StretchDIBits(cacheDC, 0, 0, destW, destH,
                            0, 0, destW, destH,
                            buffer, &bmi, DIB_RGB_COLORS, SRCCOPY);

                        FPDFBitmap_Destroy(bmp);
                        FPDF_ClosePage(p);
                    }
                }
            }

            // Blit Layer 1 to screen
            BitBlt(hdc, destX, destY, destW, destH, cacheDC, 0, 0, SRCCOPY);
            SelectObject(cacheDC, oldBaseBmp);
            DeleteDC(cacheDC);

            // Save clean base surface into Layer 1 cache
            auto existingIt = m_basePageCache.find(pageIdx);
            if (existingIt != m_basePageCache.end() && existingIt->second.hBitmap) {
                DeleteObject(existingIt->second.hBitmap);
            }
            m_basePageCache[pageIdx] = { hBaseBmp, destW, destH, m_zoom };
            baseRendered = true;
        }
    }

    // =========================================================================
    // LAYER 2: ANNOTATION OVERLAY (32-bit Transparent PARGB Surface)
    // =========================================================================
    bool hasActiveAnnots = false;
    for (const auto& a : item.annotations) {
        if (a.is_active) {
            hasActiveAnnots = true;
            break;
        }
    }

    if (!hasActiveAnnots) {
        // Zero active annotations: Done immediately!
        return;
    }

    auto itAnnot = m_annotOverlayCache.find(pageIdx);
    if (itAnnot != m_annotOverlayCache.end() && itAnnot->second.hBitmap) {
        if (itAnnot->second.width == destW && itAnnot->second.height == destH) {
            // Exact resolution match: Instant AlphaBlend (< 0.1ms)
            HDC annotDC = CreateCompatibleDC(hdc);
            HBITMAP oldAnnotBmp = (HBITMAP)SelectObject(annotDC, itAnnot->second.hBitmap);
            BLENDFUNCTION bf = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
            AlphaBlend(hdc, destX, destY, destW, destH, annotDC, 0, 0, destW, destH, bf);
            SelectObject(annotDC, oldAnnotBmp);
            DeleteDC(annotDC);
            return;
        } else if (m_isZooming) {
            // Stretched AlphaBlend during active zooming
            HDC annotDC = CreateCompatibleDC(hdc);
            HBITMAP oldAnnotBmp = (HBITMAP)SelectObject(annotDC, itAnnot->second.hBitmap);
            BLENDFUNCTION bf = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
            AlphaBlend(hdc, destX, destY, destW, destH, annotDC, 0, 0, itAnnot->second.width, itAnnot->second.height, bf);
            SelectObject(annotDC, oldAnnotBmp);
            DeleteDC(annotDC);
            return;
        }
    }

    // Build fresh Layer 2 Overlay (32-bit PARGB DIBSection)
    BITMAPINFO bmi = { 0 };
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = destW;
    bmi.bmiHeader.biHeight = -destH; // Top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* pBits = NULL;
    HBITMAP hOverlay = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &pBits, NULL, 0);
    if (hOverlay && pBits) {
        memset(pBits, 0, destW * destH * 4); // Clear to fully transparent
        Gdiplus::Bitmap gdiBmp(destW, destH, destW * 4, PixelFormat32bppPARGB, (BYTE*)pBits);
        Gdiplus::Graphics g(&gdiBmp);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);

        RenderAnnotationsToGraphics(g, pageIdx, destW, destH, item.is_blank_page);

        // AlphaBlend to screen
        HDC annotDC = CreateCompatibleDC(hdc);
        HBITMAP oldAnnotBmp = (HBITMAP)SelectObject(annotDC, hOverlay);
        BLENDFUNCTION bf = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
        AlphaBlend(hdc, destX, destY, destW, destH, annotDC, 0, 0, destW, destH, bf);
        SelectObject(annotDC, oldAnnotBmp);
        DeleteDC(annotDC);

        // Requirement 2: Do NOT maintain dual bitmaps (Base + Transparent Overlay) at zoom > 150%!
        // Release intermediate buffer immediately after compositing to screen
        if (m_zoom > 1.5f) {
            DeleteObject(hOverlay);
        } else {
            // Cache Layer 2 Overlay only at normal/low zoom levels
            auto itOld = m_annotOverlayCache.find(pageIdx);
            if (itOld != m_annotOverlayCache.end() && itOld->second.hBitmap) {
                DeleteObject(itOld->second.hBitmap);
            }
            m_annotOverlayCache[pageIdx] = { hOverlay, destW, destH, m_zoom, true };
        }
    }
}

void PDFApp::RenderThumbnailToDC(HDC hdc, int pageIdx, int destX, int destY, int destW, int destH) {
    if (!HasDocument() || pageIdx < 0 || pageIdx >= (int)m_activePages.size()) {
        RECT rc = { destX, destY, destX + destW, destY + destH };
        FillRect(hdc, &rc, (HBRUSH)GetStockObject(WHITE_BRUSH));
        return;
    }

    const PageItem& item = m_activePages[pageIdx];
    if (item.is_blank_page) {
        RECT rc = { destX, destY, destX + destW, destY + destH };
        FillRect(hdc, &rc, (HBRUSH)GetStockObject(WHITE_BRUSH));
        RenderAnnotationsToDC(hdc, pageIdx, destX, destY, destW, destH);
        return;
    }

    FPDF_DOCUMENT doc = NULL;
    auto itDoc = m_docStore.find(item.source_file_id);
    if (itDoc != m_docStore.end() && itDoc->second.doc) {
        doc = itDoc->second.doc;
    } else if (!m_docStore.empty()) {
        // Fallback recovery: use primary document in docStore
        doc = m_docStore.begin()->second.doc;
    }

    if (!doc) {
        RECT rc = { destX, destY, destX + destW, destY + destH };
        FillRect(hdc, &rc, (HBRUSH)GetStockObject(WHITE_BRUSH));
        return;
    }

    int pageCount = FPDF_GetPageCount(doc);
    int safeIdx = std::max(0, std::min(pageCount - 1, item.original_page_index));
    FPDF_PAGE p = FPDF_LoadPage(doc, safeIdx);
    if (!p) {
        RECT rc = { destX, destY, destX + destW, destY + destH };
        FillRect(hdc, &rc, (HBRUSH)GetStockObject(WHITE_BRUSH));
        return;
    }

    EnsurePageRotation(p, item);

    // Sync exact page dimensions using FPDF_GetPageWidthF / FPDF_GetPageHeightF
    double realW = (double)FPDF_GetPageWidthF(p);
    double realH = (double)FPDF_GetPageHeightF(p);
    if (realW > 1.0 && realH > 1.0 && (std::abs(realW - item.widthPt) > 1.0 || std::abs(realH - item.heightPt) > 1.0)) {
        PageItem& nonConstItem = m_activePages[pageIdx];
        nonConstItem.widthPt = realW;
        nonConstItem.heightPt = realH;
        if (pageIdx < (int)m_pages.size()) {
            m_pages[pageIdx].widthPt = realW;
            m_pages[pageIdx].heightPt = realH;
        }
    }

    FPDF_BITMAP bmp = FPDFBitmap_Create(destW, destH, 0);
    FPDFBitmap_FillRect(bmp, 0, 0, destW, destH, 0xFFFFFFFF);
    FPDF_RenderPageBitmap(bmp, p, 0, 0, destW, destH, 0, FPDF_ANNOT);

    const void* buffer = FPDFBitmap_GetBuffer(bmp);
    int stride = FPDFBitmap_GetStride(bmp);
    ApplyMultiplyHighlightsToPixelBuffer((BYTE*)buffer, stride, 0, 0, destW, destH, destW, destH, item);

    BITMAPINFO bmi = { 0 };
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = destW;
    bmi.bmiHeader.biHeight = -destH;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    StretchDIBits(hdc, destX, destY, destW, destH,
        0, 0, destW, destH,
        buffer, &bmi, DIB_RGB_COLORS, SRCCOPY);

    FPDFBitmap_Destroy(bmp);
    FPDF_ClosePage(p);

    // Overlay remaining non-rectangular annotations (free-form polygon / ink) on thumbnail
    RenderAnnotationsToDC(hdc, pageIdx, destX, destY, destW, destH, false);
}

static float DistanceSqPointToSegment(float px, float py, float x1, float y1, float x2, float y2) {
    float dx = x2 - x1;
    float dy = y2 - y1;
    float l2 = dx * dx + dy * dy;
    if (l2 < 0.0001f) {
        float ex = px - x1;
        float ey = py - y1;
        return ex * ex + ey * ey;
    }
    float t = ((px - x1) * dx + (py - y1) * dy) / l2;
    t = std::max(0.0f, std::min(1.0f, t));
    float projX = x1 + t * dx;
    float projY = y1 + t * dy;
    float ex = px - projX;
    float ey = py - projY;
    return ex * ex + ey * ey;
}

static bool PointInPolygon(float px, float py, const std::vector<POINTFLOAT>& poly, int pageDisplayX, int pageDisplayY, double scaleX, double scaleY, double ptH) {
    bool inside = false;
    size_t n = poly.size();
    for (size_t i = 0, j = n - 1; i < n; j = i++) {
        float xi = (float)(pageDisplayX + poly[i].x * scaleX);
        float yi = (float)(pageDisplayY + (ptH - poly[i].y) * scaleY);
        float xj = (float)(pageDisplayX + poly[j].x * scaleX);
        float yj = (float)(pageDisplayY + (ptH - poly[j].y) * scaleY);
        if (((yi > py) != (yj > py)) &&
            (px < (xj - xi) * (py - yi) / ((yj - yi) != 0.0f ? (yj - yi) : 0.0001f) + xi)) {
            inside = !inside;
        }
    }
    return inside;
}

bool PDFApp::EraseAnnotationAt(int pageIdx, int screenX, int screenY, int pageDisplayX, int pageDisplayY, int pageDisplayW, int pageDisplayH, bool recordUndo) {
    if (!HasDocument() || pageIdx < 0 || pageIdx >= (int)m_activePages.size()) return false;

    PageItem& item = m_activePages[pageIdx];
    if (item.annotations.empty()) return false;

    double ptW = item.widthPt;
    double ptH = item.heightPt;
    if (ptW <= 0.0 || ptH <= 0.0 || pageDisplayW <= 0 || pageDisplayH <= 0) return false;

    double scaleX = (double)pageDisplayW / ptW;
    double scaleY = (double)pageDisplayH / ptH;

    bool erasedAny = false;

    for (int i = (int)item.annotations.size() - 1; i >= 0; --i) {
        auto& a = item.annotations[i];
        if (!a.is_active) continue; // Skip already inactive / hidden strokes
        bool isHit = false;

        if (a.type == ANNOT_INK && a.points.size() > 1) {
            float hitRadius = std::max(10.0f, (a.strokeWidth * (float)scaleX) / 2.0f + 8.0f);
            float hitRadiusSq = hitRadius * hitRadius;

            for (size_t k = 0; k < a.points.size() - 1; ++k) {
                float sx1 = (float)(pageDisplayX + a.points[k].x * scaleX);
                float sy1 = (float)(pageDisplayY + (ptH - a.points[k].y) * scaleY);
                float sx2 = (float)(pageDisplayX + a.points[k + 1].x * scaleX);
                float sy2 = (float)(pageDisplayY + (ptH - a.points[k + 1].y) * scaleY);

                float dSq = DistanceSqPointToSegment((float)screenX, (float)screenY, sx1, sy1, sx2, sy2);
                if (dSq <= hitRadiusSq) {
                    isHit = true;
                    break;
                }
            }
        } else if (a.type == ANNOT_HIGHLIGHT_POLYGON && a.points.size() >= 3) {
            if (PointInPolygon((float)screenX, (float)screenY, a.points, pageDisplayX, pageDisplayY, scaleX, scaleY, ptH)) {
                isHit = true;
            } else {
                float hitRadiusSq = 64.0f;
                for (size_t k = 0; k < a.points.size(); ++k) {
                    size_t nextK = (k + 1) % a.points.size();
                    float sx1 = (float)(pageDisplayX + a.points[k].x * scaleX);
                    float sy1 = (float)(pageDisplayY + (ptH - a.points[k].y) * scaleY);
                    float sx2 = (float)(pageDisplayX + a.points[nextK].x * scaleX);
                    float sy2 = (float)(pageDisplayY + (ptH - a.points[nextK].y) * scaleY);
                    if (DistanceSqPointToSegment((float)screenX, (float)screenY, sx1, sy1, sx2, sy2) <= hitRadiusSq) {
                        isHit = true;
                        break;
                    }
                }
            }
        } else if (a.type == ANNOT_HIGHLIGHT) {
            auto hitRect = [&](float rx1, float ry1, float rx2, float ry2) -> bool {
                float x1 = (float)(pageDisplayX + rx1 * scaleX);
                float x2 = (float)(pageDisplayX + rx2 * scaleX);
                float yTop = (float)(pageDisplayY + (ptH - ry2) * scaleY);
                float yBottom = (float)(pageDisplayY + (ptH - ry1) * scaleY);

                float rLeft = std::min(x1, x2) - 8.0f;
                float rRight = std::max(x1, x2) + 8.0f;
                float rTop = std::min(yTop, yBottom) - 8.0f;
                float rBottom = std::max(yTop, yBottom) + 8.0f;
                return (screenX >= rLeft && screenX <= rRight && screenY >= rTop && screenY <= rBottom);
            };

            if (!a.rects.empty()) {
                for (const auto& rc : a.rects) {
                    if (hitRect(rc.left, rc.bottom, rc.right, rc.top)) {
                        isHit = true;
                        break;
                    }
                }
            } else {
                isHit = hitRect(a.rectX1, a.rectY1, a.rectX2, a.rectY2);
            }
        }

        if (isHit) {
            if (recordUndo && !erasedAny) {
                RecordStateBeforeEdit();
            }
            a.is_active = false; // Soft Erase: Instant hidden flag
            erasedAny = true;
        }
    }

    if (erasedAny) {
        InvalidatePageCache(pageIdx);
        if (m_hWndSidebar && m_sidebarVisible) {
            NavigationSidebar::InvalidatePageThumbnail(m_hWndSidebar, pageIdx);
        }
    }

    return erasedAny;
}

void PDFApp::SetHighlightEverywhere(bool val) {
    m_highlightEverywhere = val;
    SessionHistory::Instance().SetHighlightEverywhere(val);
}

void PDFApp::SetFreeFormHighlight(bool val) {
    m_freeFormHighlight = val;
    SessionHistory::Instance().SetFreeFormHighlight(val);
}

void PDFApp::ApplyHighlight(int pageIdx, float x1, float y1, float x2, float y2) {
    if (!HasDocument() || pageIdx < 0 || pageIdx >= (int)m_activePages.size()) return;

    RecordStateBeforeEdit();

    AnnotationItem annot;
    annot.id = ++m_nextAnnotId;
    annot.type = ANNOT_HIGHLIGHT;
    annot.rectX1 = std::min(x1, x2);
    annot.rectY1 = std::min(y1, y2);
    annot.rectX2 = std::max(x1, x2);
    annot.rectY2 = std::max(y1, y2);
    annot.rects.push_back({ annot.rectX1, annot.rectY2, annot.rectX2, annot.rectY1 });
    annot.color = m_highlightConfig.color;
    annot.strokeWidth = m_highlightConfig.strokeWidth;
    annot.opacity = m_highlightConfig.opacity;
    annot.is_active = true;

    m_activePages[pageIdx].annotations.push_back(annot);

    InvalidatePageCache(pageIdx);
    if (m_hWndSidebar && m_sidebarVisible) {
        NavigationSidebar::InvalidatePageThumbnail(m_hWndSidebar, pageIdx);
    }
    CommitStateAfterEdit();
    RefreshAllViews();
}

void PDFApp::ApplyHighlightRects(int pageIdx, const std::vector<FS_RECTF>& pdfVisualRects) {
    if (!HasDocument() || pageIdx < 0 || pageIdx >= (int)m_activePages.size() || pdfVisualRects.empty()) return;

    RecordStateBeforeEdit();

    AnnotationItem annot;
    annot.id = ++m_nextAnnotId;
    annot.type = ANNOT_HIGHLIGHT;
    annot.rects = pdfVisualRects;
    annot.rectX1 = pdfVisualRects[0].left;
    annot.rectY1 = pdfVisualRects[0].bottom;
    annot.rectX2 = pdfVisualRects[0].right;
    annot.rectY2 = pdfVisualRects[0].top;
    for (const auto& r : pdfVisualRects) {
        annot.rectX1 = std::min(annot.rectX1, std::min(r.left, r.right));
        annot.rectY1 = std::min(annot.rectY1, std::min(r.bottom, r.top));
        annot.rectX2 = std::max(annot.rectX2, std::max(r.left, r.right));
        annot.rectY2 = std::max(annot.rectY2, std::max(r.bottom, r.top));
    }
    annot.color = m_highlightConfig.color;
    annot.strokeWidth = m_highlightConfig.strokeWidth;
    annot.opacity = m_highlightConfig.opacity;
    annot.is_active = true;

    m_activePages[pageIdx].annotations.push_back(annot);

    InvalidatePageCache(pageIdx);
    if (m_hWndSidebar && m_sidebarVisible) {
        NavigationSidebar::InvalidatePageThumbnail(m_hWndSidebar, pageIdx);
    }
    CommitStateAfterEdit();
    RefreshAllViews();
}

void PDFApp::ApplyFreeFormHighlight(int pageIdx, const std::vector<POINT>& screenPoints, int pageX, int pageY, int pageW, int pageH) {
    if (!HasDocument() || pageIdx < 0 || pageIdx >= (int)m_activePages.size() || screenPoints.size() < 3) return;
    if (pageW <= 0 || pageH <= 0) return;

    RecordStateBeforeEdit();

    double ptW = m_pages[pageIdx].widthPt;
    double ptH = m_pages[pageIdx].heightPt;

    AnnotationItem annot;
    annot.id = ++m_nextAnnotId;
    annot.type = ANNOT_HIGHLIGHT_POLYGON;
    annot.color = m_highlightConfig.color;
    annot.strokeWidth = m_highlightConfig.strokeWidth;
    annot.opacity = m_highlightConfig.opacity;
    annot.is_active = true;
    annot.points.reserve(screenPoints.size());

    for (const auto& pt : screenPoints) {
        float relX = std::clamp((float)(pt.x - pageX), 0.0f, (float)pageW);
        float relY = std::clamp((float)(pt.y - pageY), 0.0f, (float)pageH);
        float pdfX = (float)(relX * (ptW / (double)pageW));
        float pdfY = (float)(((double)pageH - relY) * (ptH / (double)pageH));
        annot.points.push_back({ pdfX, pdfY });
    }

    m_activePages[pageIdx].annotations.push_back(annot);

    InvalidateAnnotCache(pageIdx);
    if (m_hWndSidebar && m_sidebarVisible) {
        NavigationSidebar::InvalidatePageThumbnail(m_hWndSidebar, pageIdx);
    }
    CommitStateAfterEdit();
    RefreshAllViews();
}

bool PDFApp::LoadPageForInteraction(int pageIdx, FPDF_PAGE& outPage, FPDF_TEXTPAGE& outTextPage) {
    outPage = nullptr;
    outTextPage = nullptr;
    if (!HasDocument() || pageIdx < 0 || pageIdx >= (int)m_activePages.size()) return false;
    const PageItem& item = m_activePages[pageIdx];
    if (item.is_blank_page) return false;

    FPDF_DOCUMENT doc = nullptr;
    auto itDoc = m_docStore.find(item.source_file_id);
    if (itDoc != m_docStore.end() && itDoc->second.doc) {
        doc = itDoc->second.doc;
    } else if (!m_docStore.empty()) {
        doc = m_docStore.begin()->second.doc;
    }
    if (!doc) return false;

    int pageCount = FPDF_GetPageCount(doc);
    int safeIdx = std::max(0, std::min(pageCount - 1, item.original_page_index));
    outPage = FPDF_LoadPage(doc, safeIdx);
    if (!outPage) return false;

    EnsurePageRotation(outPage, item);
    outTextPage = FPDFText_LoadPage(outPage);
    if (!outTextPage) {
        FPDF_ClosePage(outPage);
        outPage = nullptr;
        return false;
    }
    return true;
}

void PDFApp::ClosePageForInteraction(FPDF_PAGE page, FPDF_TEXTPAGE textPage) {
    if (textPage) FPDFText_ClosePage(textPage);
    if (page) FPDF_ClosePage(page);
}

bool PDFApp::ComputeTextHighlightRects(FPDF_PAGE page, FPDF_TEXTPAGE textPage, int pageIdx,
    int startRelX, int startRelY, int curRelX, int curRelY, int pageW, int pageH,
    int& inOutStartCharIdx, int& inOutLastValidEndCharIdx, std::vector<FS_RECTF>& outVisualRects) {
    outVisualRects.clear();
    if (!page || !textPage || pageIdx < 0 || pageIdx >= (int)m_activePages.size() || pageW <= 0 || pageH <= 0) {
        return false;
    }

    const PageItem& item = m_activePages[pageIdx];
    double ptW = item.widthPt;
    double ptH = item.heightPt;
    if (ptW <= 0.0 || ptH <= 0.0) return false;

    if (inOutStartCharIdx < 0) {
        double sx = 0.0, sy = 0.0;
        if (FPDF_DeviceToPage(page, 0, 0, pageW, pageH, 0, startRelX, startRelY, &sx, &sy)) {
            inOutStartCharIdx = FPDFText_GetCharIndexAtPos(textPage, sx, sy, 14.0, 14.0);
            if (inOutStartCharIdx < 0) {
                inOutStartCharIdx = FPDFText_GetCharIndexAtPos(textPage, sx, sy, 28.0, 18.0);
            }
        }
    }

    double cx = 0.0, cy = 0.0;
    int endCharIdx = -1;
    if (FPDF_DeviceToPage(page, 0, 0, pageW, pageH, 0, curRelX, curRelY, &cx, &cy)) {
        endCharIdx = FPDFText_GetCharIndexAtPos(textPage, cx, cy, 14.0, 14.0);
        if (endCharIdx < 0) {
            endCharIdx = FPDFText_GetCharIndexAtPos(textPage, cx, cy, 28.0, 18.0);
        }
    }

    if (inOutStartCharIdx < 0 && endCharIdx >= 0) {
        inOutStartCharIdx = endCharIdx;
    }
    if (endCharIdx >= 0) {
        inOutLastValidEndCharIdx = endCharIdx;
    } else {
        endCharIdx = inOutLastValidEndCharIdx;
    }

    if (inOutStartCharIdx < 0 || endCharIdx < 0) {
        return false;
    }

    int idxA = std::min(inOutStartCharIdx, endCharIdx);
    int idxB = std::max(inOutStartCharIdx, endCharIdx);
    int count = idxB - idxA + 1;
    int rectCount = FPDFText_CountRects(textPage, idxA, count);
    if (rectCount <= 0) return false;

    int vScaleW = std::max(1, (int)std::round(ptW * 100.0));
    int vScaleH = std::max(1, (int)std::round(ptH * 100.0));

    auto pdfBoxToVisual = [&](double l, double t, double rgt, double b, FS_RECTF& outV) -> bool {
        int dx1 = 0, dy1 = 0, dx2 = 0, dy2 = 0;
        if (!FPDF_PageToDevice(page, 0, 0, vScaleW, vScaleH, 0, l, t, &dx1, &dy1) ||
            !FPDF_PageToDevice(page, 0, 0, vScaleW, vScaleH, 0, rgt, b, &dx2, &dy2)) {
            return false;
        }
        float vx1 = (float)((double)dx1 / 100.0);
        float vx2 = (float)((double)dx2 / 100.0);
        float vy1 = (float)(ptH - (double)dy1 / 100.0);
        float vy2 = (float)(ptH - (double)dy2 / 100.0);
        outV.left = std::clamp(std::min(vx1, vx2), 0.0f, (float)ptW);
        outV.right = std::clamp(std::max(vx1, vx2), 0.0f, (float)ptW);
        outV.bottom = std::clamp(std::min(vy1, vy2), 0.0f, (float)ptH);
        outV.top = std::clamp(std::max(vy1, vy2), 0.0f, (float)ptH);
        return true;
    };

    // Build full line-height bands across characters on the lines around the selection
    // using FPDFText_GetLooseCharBox + FPDFText_GetFontSize so even tiny punctuation ('.', '-')
    // gets the exact uniform line height of the entire text line.
    struct LineBand {
        float bottom;
        float top;
    };
    std::vector<LineBand> lineBands;
    int totalPageChars = FPDFText_CountChars(textPage);
    if (totalPageChars > 0) {
        int scanStart = std::max(0, idxA - 80);
        int scanEnd = std::min(totalPageChars - 1, idxB + 80);
        for (int k = scanStart; k <= scanEnd; ++k) {
            unsigned int ch = FPDFText_GetUnicode(textPage, k);
            if (ch == '\r' || ch == '\n') continue;

            FS_RECTF lr = { 0 };
            FS_RECTF vLoose = { 0 };
            bool gotLoose = FPDFText_GetLooseCharBox(textPage, k, &lr) &&
                            pdfBoxToVisual(lr.left, lr.top, lr.right, lr.bottom, vLoose) &&
                            (vLoose.top - vLoose.bottom > 0.5f);
            if (!gotLoose) {
                double ox = 0.0, oy = 0.0;
                double fs = FPDFText_GetFontSize(textPage, k);
                if (fs > 0.5 && FPDFText_GetCharOrigin(textPage, k, &ox, &oy)) {
                    pdfBoxToVisual(ox, oy + fs * 0.90, ox + fs * 0.5, oy - fs * 0.25, vLoose);
                    gotLoose = (vLoose.top - vLoose.bottom > 0.5f);
                }
            }
            if (!gotLoose) continue;

            // Also include tight CharBox vertical extremes in case stacked Vietnamese diacritics extend above loose box
            double cbL = 0, cbR = 0, cbB = 0, cbT = 0;
            FS_RECTF vTight = { 0 };
            if (FPDFText_GetCharBox(textPage, k, &cbL, &cbR, &cbB, &cbT) &&
                pdfBoxToVisual(cbL, cbT, cbR, cbB, vTight) &&
                (vTight.top - vTight.bottom > 0.05f)) {
                vLoose.top = std::max(vLoose.top, vTight.top);
                vLoose.bottom = std::min(vLoose.bottom, vTight.bottom);
            }

            float midY = (vLoose.top + vLoose.bottom) * 0.5f;
            float h = vLoose.top - vLoose.bottom;
            bool matchedBand = false;
            for (auto& band : lineBands) {
                float bMid = (band.top + band.bottom) * 0.5f;
                float bH = band.top - band.bottom;
                float overlap = std::min(band.top, vLoose.top) - std::max(band.bottom, vLoose.bottom);
                if (overlap > 0.35f * std::min(h, bH) || std::abs(bMid - midY) <= 0.4f * std::max(h, bH)) {
                    band.bottom = std::min(band.bottom, vLoose.bottom);
                    band.top = std::max(band.top, vLoose.top);
                    matchedBand = true;
                    break;
                }
            }
            if (!matchedBand) {
                lineBands.push_back({ vLoose.bottom, vLoose.top });
            }
        }
    }

    std::vector<FS_RECTF> rawRects;
    rawRects.reserve(rectCount);
    for (int r = 0; r < rectCount; ++r) {
        double l = 0.0, t = 0.0, rgt = 0.0, b = 0.0;
        if (FPDFText_GetRect(textPage, r, &l, &t, &rgt, &b)) {
            FS_RECTF vRect;
            if (pdfBoxToVisual(l, t, rgt, b, vRect) &&
                vRect.right - vRect.left > 0.05f && vRect.top - vRect.bottom > 0.05f) {
                // Normalize vertical bounds (bottom, top) to the full line band height
                if (!lineBands.empty()) {
                    float rMidY = (vRect.top + vRect.bottom) * 0.5f;
                    int bestIdx = -1;
                    float bestScore = 1e9f;
                    for (int bi = 0; bi < (int)lineBands.size(); ++bi) {
                        const auto& band = lineBands[bi];
                        if (vRect.bottom >= band.bottom - 3.0f && vRect.top <= band.top + 3.0f) {
                            float bMid = (band.top + band.bottom) * 0.5f;
                            float dist = std::abs(rMidY - bMid);
                            if (dist < bestScore) {
                                bestScore = dist;
                                bestIdx = bi;
                            }
                        }
                    }
                    if (bestIdx >= 0) {
                        vRect.bottom = std::min(vRect.bottom, lineBands[bestIdx].bottom);
                        vRect.top = std::max(vRect.top, lineBands[bestIdx].top);
                    }
                }
                rawRects.push_back(vRect);
            }
        }
    }

    if (rawRects.empty()) return false;

    // Sort visually top-to-bottom (top descending), then left-to-right (left ascending)
    std::sort(rawRects.begin(), rawRects.end(), [](const FS_RECTF& a, const FS_RECTF& b) {
        float midYA = (a.top + a.bottom) * 0.5f;
        float midYB = (b.top + b.bottom) * 0.5f;
        float tol = std::max(4.5f, 0.45f * std::max(a.top - a.bottom, b.top - b.bottom));
        if (std::abs(midYA - midYB) > tol) {
            return midYA > midYB; // Higher visual Y first (bottom-left origin)
        }
        return a.left < b.left;
    });

    // Group & merge adjacent glyphs/words/hyphens on the same text line into one continuous bar
    std::vector<FS_RECTF> mergedLines;
    mergedLines.reserve(rawRects.size());
    for (const auto& r : rawRects) {
        bool merged = false;
        float rMidY = (r.top + r.bottom) * 0.5f;
        float rH = r.top - r.bottom;
        for (auto& m : mergedLines) {
            float mMidY = (m.top + m.bottom) * 0.5f;
            float mH = m.top - m.bottom;
            float maxH = std::max(rH, mH);
            float minH = std::min(rH, mH);
            float overlapY = std::min(m.top, r.top) - std::max(m.bottom, r.bottom);
            bool sameLineY = (overlapY > 0.25f * minH) || (std::abs(mMidY - rMidY) <= std::max(4.5f, 0.48f * maxH));
            if (sameLineY) {
                float gapX = std::max(m.left, r.left) - std::min(m.right, r.right);
                if (gapX <= std::max(220.0f, 16.0f * maxH)) {
                    m.left = std::min(m.left, r.left);
                    m.right = std::max(m.right, r.right);
                    m.bottom = std::min(m.bottom, r.bottom);
                    m.top = std::max(m.top, r.top);
                    merged = true;
                    break;
                }
            }
        }
        if (!merged) {
            mergedLines.push_back(r);
        }
    }

    // Keep left/right tight (±1pt) while adding uniform vertical padding around the full line height
    // so Vietnamese diacritics (e.g. Ắ, Ự, Ỗ) and descenders are fully enclosed
    outVisualRects.reserve(mergedLines.size());
    for (auto m : mergedLines) {
        m.left = std::max(0.0f, m.left - 1.0f);
        m.right = std::min((float)ptW, m.right + 1.0f);
        m.bottom = std::max(0.0f, m.bottom - 1.5f);
        m.top = std::min((float)ptH, m.top + 1.5f);
        outVisualRects.push_back(m);
    }

    // Textglide-style seamless 1-shape vertical bridging:
    // Snap consecutive rows within the same paragraph/formula/matrix block so they meet cleanly
    // at their midpoint with zero white gaps and zero vertical overlap seams.
    for (size_t i = 0; i + 1 < outVisualRects.size(); ++i) {
        FS_RECTF& prev = outVisualRects[i];
        FS_RECTF& curr = outVisualRects[i + 1];
        float maxRowH = std::max(prev.top - prev.bottom, curr.top - curr.bottom);
        float gapY = prev.bottom - curr.top; // >0: gap, <0: overlap
        bool horizNear = (std::min(prev.right, curr.right) >= std::max(prev.left, curr.left) - 18.0f);
        if (horizNear && gapY <= std::max(26.0f, 2.0f * maxRowH)) {
            float midY = (prev.bottom + curr.top) * 0.5f;
            prev.bottom = std::min(prev.top, midY);
            curr.top = std::max(curr.bottom, midY);
        }
    }

    return !outVisualRects.empty();
}

bool PDFApp::HasTextAtDevicePos(int pageIdx, int relX, int relY, int pageW, int pageH) {
    FPDF_PAGE page = nullptr;
    FPDF_TEXTPAGE textPage = nullptr;
    if (!LoadPageForInteraction(pageIdx, page, textPage)) return false;
    double px = 0.0, py = 0.0;
    bool hit = false;
    if (FPDF_DeviceToPage(page, 0, 0, pageW, pageH, 0, relX, relY, &px, &py)) {
        hit = (FPDFText_GetCharIndexAtPos(textPage, px, py, 8.0, 8.0) >= 0);
    }
    ClosePageForInteraction(page, textPage);
    return hit;
}

bool PDFApp::HitTestImageObject(int pageIdx, int relX, int relY, int pageW, int pageH, int& outObjIdx, FS_RECTF& outVisualRect) {
    outObjIdx = -1;
    outVisualRect = { 0, 0, 0, 0 };
    if (!HasDocument() || pageIdx < 0 || pageIdx >= (int)m_activePages.size() || pageW <= 0 || pageH <= 0) return false;
    const PageItem& item = m_activePages[pageIdx];
    if (item.is_blank_page || item.widthPt <= 0.0 || item.heightPt <= 0.0) return false;

    FPDF_DOCUMENT doc = nullptr;
    auto itDoc = m_docStore.find(item.source_file_id);
    if (itDoc != m_docStore.end() && itDoc->second.doc) {
        doc = itDoc->second.doc;
    } else if (!m_docStore.empty()) {
        doc = m_docStore.begin()->second.doc;
    }
    if (!doc) return false;

    int pageCount = FPDF_GetPageCount(doc);
    int safeIdx = std::max(0, std::min(pageCount - 1, item.original_page_index));
    FPDF_PAGE page = FPDF_LoadPage(doc, safeIdx);
    if (!page) return false;
    EnsurePageRotation(page, item);

    double px = 0.0, py = 0.0;
    bool found = false;
    if (FPDF_DeviceToPage(page, 0, 0, pageW, pageH, 0, relX, relY, &px, &py)) {
        int objCount = FPDFPage_CountObjects(page);
        int vScaleW = std::max(1, (int)std::round(item.widthPt * 100.0));
        int vScaleH = std::max(1, (int)std::round(item.heightPt * 100.0));
        for (int i = objCount - 1; i >= 0; --i) {
            FPDF_PAGEOBJECT obj = FPDFPage_GetObject(page, i);
            if (!obj || FPDFPageObj_GetType(obj) != FPDF_PAGEOBJ_IMAGE) continue;
            float l = 0, b = 0, r = 0, t = 0;
            if (FPDFPageObj_GetBounds(obj, &l, &b, &r, &t)) {
                float minX = std::min(l, r), maxX = std::max(l, r);
                float minY = std::min(b, t), maxY = std::max(b, t);
                if (px >= (double)minX - 2.0 && px <= (double)maxX + 2.0 &&
                    py >= (double)minY - 2.0 && py <= (double)maxY + 2.0) {
                    int dx1 = 0, dy1 = 0, dx2 = 0, dy2 = 0;
                    if (FPDF_PageToDevice(page, 0, 0, vScaleW, vScaleH, 0, minX, maxY, &dx1, &dy1) &&
                        FPDF_PageToDevice(page, 0, 0, vScaleW, vScaleH, 0, maxX, minY, &dx2, &dy2)) {
                        float vx1 = (float)((double)dx1 / 100.0);
                        float vx2 = (float)((double)dx2 / 100.0);
                        float vy1 = (float)(item.heightPt - (double)dy1 / 100.0);
                        float vy2 = (float)(item.heightPt - (double)dy2 / 100.0);
                        outVisualRect.left = std::clamp(std::min(vx1, vx2), 0.0f, (float)item.widthPt);
                        outVisualRect.right = std::clamp(std::max(vx1, vx2), 0.0f, (float)item.widthPt);
                        outVisualRect.bottom = std::clamp(std::min(vy1, vy2), 0.0f, (float)item.heightPt);
                        outVisualRect.top = std::clamp(std::max(vy1, vy2), 0.0f, (float)item.heightPt);
                        outObjIdx = i;
                        found = true;
                        break;
                    }
                }
            }
        }
    }

    FPDF_ClosePage(page);
    return found;
}

bool PDFApp::FindImageInDeviceRect(int pageIdx, int relX1, int relY1, int relX2, int relY2, int pageW, int pageH, int& outObjIdx, FS_RECTF& outVisualRect) {
    outObjIdx = -1;
    outVisualRect = { 0, 0, 0, 0 };
    if (!HasDocument() || pageIdx < 0 || pageIdx >= (int)m_activePages.size() || pageW <= 0 || pageH <= 0) return false;
    const PageItem& item = m_activePages[pageIdx];
    if (item.is_blank_page || item.widthPt <= 0.0 || item.heightPt <= 0.0) return false;

    FPDF_DOCUMENT doc = nullptr;
    auto itDoc = m_docStore.find(item.source_file_id);
    if (itDoc != m_docStore.end() && itDoc->second.doc) {
        doc = itDoc->second.doc;
    } else if (!m_docStore.empty()) {
        doc = m_docStore.begin()->second.doc;
    }
    if (!doc) return false;

    int pageCount = FPDF_GetPageCount(doc);
    int safeIdx = std::max(0, std::min(pageCount - 1, item.original_page_index));
    FPDF_PAGE page = FPDF_LoadPage(doc, safeIdx);
    if (!page) return false;
    EnsurePageRotation(page, item);

    double px1 = 0.0, py1 = 0.0, px2 = 0.0, py2 = 0.0;
    bool found = false;
    if (FPDF_DeviceToPage(page, 0, 0, pageW, pageH, 0, relX1, relY1, &px1, &py1) &&
        FPDF_DeviceToPage(page, 0, 0, pageW, pageH, 0, relX2, relY2, &px2, &py2)) {
        double selMinX = std::min(px1, px2), selMaxX = std::max(px1, px2);
        double selMinY = std::min(py1, py2), selMaxY = std::max(py1, py2);
        int objCount = FPDFPage_CountObjects(page);
        int vScaleW = std::max(1, (int)std::round(item.widthPt * 100.0));
        int vScaleH = std::max(1, (int)std::round(item.heightPt * 100.0));
        for (int i = objCount - 1; i >= 0; --i) {
            FPDF_PAGEOBJECT obj = FPDFPage_GetObject(page, i);
            if (!obj || FPDFPageObj_GetType(obj) != FPDF_PAGEOBJ_IMAGE) continue;
            float l = 0, b = 0, r = 0, t = 0;
            if (FPDFPageObj_GetBounds(obj, &l, &b, &r, &t)) {
                float minX = std::min(l, r), maxX = std::max(l, r);
                float minY = std::min(b, t), maxY = std::max(b, t);
                if ((double)maxX >= selMinX && (double)minX <= selMaxX &&
                    (double)maxY >= selMinY && (double)minY <= selMaxY) {
                    int dx1 = 0, dy1 = 0, dx2 = 0, dy2 = 0;
                    if (FPDF_PageToDevice(page, 0, 0, vScaleW, vScaleH, 0, minX, maxY, &dx1, &dy1) &&
                        FPDF_PageToDevice(page, 0, 0, vScaleW, vScaleH, 0, maxX, minY, &dx2, &dy2)) {
                        float vx1 = (float)((double)dx1 / 100.0);
                        float vx2 = (float)((double)dx2 / 100.0);
                        float vy1 = (float)(item.heightPt - (double)dy1 / 100.0);
                        float vy2 = (float)(item.heightPt - (double)dy2 / 100.0);
                        outVisualRect.left = std::clamp(std::min(vx1, vx2), 0.0f, (float)item.widthPt);
                        outVisualRect.right = std::clamp(std::max(vx1, vx2), 0.0f, (float)item.widthPt);
                        outVisualRect.bottom = std::clamp(std::min(vy1, vy2), 0.0f, (float)item.heightPt);
                        outVisualRect.top = std::clamp(std::max(vy1, vy2), 0.0f, (float)item.heightPt);
                        outObjIdx = i;
                        found = true;
                        break;
                    }
                }
            }
        }
    }

    FPDF_ClosePage(page);
    return found;
}

bool PDFApp::CopyImageObjectToClipboard(int pageIdx, int objIdx) {
    if (!HasDocument() || pageIdx < 0 || pageIdx >= (int)m_activePages.size() || objIdx < 0) return false;
    const PageItem& item = m_activePages[pageIdx];
    if (item.is_blank_page) return false;

    FPDF_DOCUMENT doc = nullptr;
    auto itDoc = m_docStore.find(item.source_file_id);
    if (itDoc != m_docStore.end() && itDoc->second.doc) {
        doc = itDoc->second.doc;
    } else if (!m_docStore.empty()) {
        doc = m_docStore.begin()->second.doc;
    }
    if (!doc) return false;

    int pageCount = FPDF_GetPageCount(doc);
    int safeIdx = std::max(0, std::min(pageCount - 1, item.original_page_index));
    FPDF_PAGE page = FPDF_LoadPage(doc, safeIdx);
    if (!page) return false;
    EnsurePageRotation(page, item);

    bool ok = false;
    int objCount = FPDFPage_CountObjects(page);
    if (objIdx < objCount) {
        FPDF_PAGEOBJECT obj = FPDFPage_GetObject(page, objIdx);
        if (obj && FPDFPageObj_GetType(obj) == FPDF_PAGEOBJ_IMAGE) {
            FPDF_BITMAP bmp = FPDFImageObj_GetRenderedBitmap(doc, page, obj);
            if (!bmp) bmp = FPDFImageObj_GetBitmap(obj);
            if (bmp) {
                int w = FPDFBitmap_GetWidth(bmp);
                int h = FPDFBitmap_GetHeight(bmp);
                int stride = FPDFBitmap_GetStride(bmp);
                int fmt = FPDFBitmap_GetFormat(bmp);
                const BYTE* srcBuf = (const BYTE*)FPDFBitmap_GetBuffer(bmp);
                if (w > 0 && h > 0 && srcBuf) {
                    DWORD dibRowStride = (((DWORD)w * 3 + 3) & ~3);
                    DWORD imageSize = dibRowStride * (DWORD)h;
                    HGLOBAL hDib = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + imageSize);
                    if (hDib) {
                        BYTE* pDib = (BYTE*)GlobalLock(hDib);
                        if (pDib) {
                            BITMAPINFOHEADER* bih = (BITMAPINFOHEADER*)pDib;
                            memset(bih, 0, sizeof(BITMAPINFOHEADER));
                            bih->biSize = sizeof(BITMAPINFOHEADER);
                            bih->biWidth = (LONG)w;
                            bih->biHeight = (LONG)h;
                            bih->biPlanes = 1;
                            bih->biBitCount = 24;
                            bih->biCompression = BI_RGB;
                            bih->biSizeImage = imageSize;

                            BYTE* dstPixels = pDib + sizeof(BITMAPINFOHEADER);
                            for (int y = 0; y < h; ++y) {
                                const BYTE* sRow = srcBuf + y * stride;
                                BYTE* dRow = dstPixels + (h - 1 - y) * dibRowStride;
                                for (int x = 0; x < w; ++x) {
                                    BYTE b = 255, g = 255, r = 255;
                                    if (fmt == FPDFBitmap_Gray) {
                                        b = g = r = sRow[x];
                                    } else if (fmt == FPDFBitmap_BGR) {
                                        b = sRow[x * 3 + 0];
                                        g = sRow[x * 3 + 1];
                                        r = sRow[x * 3 + 2];
                                    } else if (fmt == FPDFBitmap_BGRx) {
                                        b = sRow[x * 4 + 0];
                                        g = sRow[x * 4 + 1];
                                        r = sRow[x * 4 + 2];
                                    } else { // FPDFBitmap_BGRA
                                        BYTE a = sRow[x * 4 + 3];
                                        if (a == 255) {
                                            b = sRow[x * 4 + 0];
                                            g = sRow[x * 4 + 1];
                                            r = sRow[x * 4 + 2];
                                        } else if (a > 0) {
                                            b = (BYTE)((sRow[x * 4 + 0] * a + 255 * (255 - a)) / 255);
                                            g = (BYTE)((sRow[x * 4 + 1] * a + 255 * (255 - a)) / 255);
                                            r = (BYTE)((sRow[x * 4 + 2] * a + 255 * (255 - a)) / 255);
                                        }
                                    }
                                    dRow[x * 3 + 0] = b;
                                    dRow[x * 3 + 1] = g;
                                    dRow[x * 3 + 2] = r;
                                }
                            }
                            GlobalUnlock(hDib);

                            if (OpenClipboard(m_hWndMain)) {
                                EmptyClipboard();
                                if (SetClipboardData(CF_DIB, hDib)) {
                                    ok = true;
                                } else {
                                    GlobalFree(hDib);
                                }
                                CloseClipboard();
                            } else {
                                GlobalFree(hDib);
                            }
                        } else {
                            GlobalFree(hDib);
                        }
                    }
                }
                FPDFBitmap_Destroy(bmp);
            }
        }
    }

    FPDF_ClosePage(page);
    return ok;
}

void PDFApp::ApplyInkPath(int pageIdx, const std::vector<POINT>& screenPoints, int pageX, int pageY, int pageW, int pageH) {
    if (!HasDocument() || pageIdx < 0 || pageIdx >= (int)m_activePages.size() || screenPoints.size() < 2) return;

    RecordStateBeforeEdit();

    double ptW = m_pages[pageIdx].widthPt;
    double ptH = m_pages[pageIdx].heightPt;

    AnnotationItem annot;
    annot.id = ++m_nextAnnotId;
    annot.type = ANNOT_INK;
    annot.rectX1 = annot.rectY1 = annot.rectX2 = annot.rectY2 = 0;
    annot.color = m_penConfig.color;
    annot.strokeWidth = m_penConfig.strokeWidth;
    annot.opacity = m_penConfig.opacity;
    annot.is_active = true;
    annot.points.reserve(screenPoints.size());

    for (const auto& pt : screenPoints) {
        float relX = (float)(pt.x - pageX);
        float relY = (float)(pt.y - pageY);
        float pdfX = (float)(relX * (ptW / (double)pageW));
        float pdfY = (float)(((double)pageH - relY) * (ptH / (double)pageH));
        annot.points.push_back({ pdfX, pdfY });
    }

    m_activePages[pageIdx].annotations.push_back(annot);

    InvalidateAnnotCache(pageIdx); // Base PDF is NOT touched!
    if (m_hWndSidebar && m_sidebarVisible) {
        NavigationSidebar::InvalidatePageThumbnail(m_hWndSidebar, pageIdx);
    }
    CommitStateAfterEdit();
    RefreshAllViews();
}

void PDFApp::ShowPrintDialog() {
    if (!HasDocument() || m_activePages.empty()) {
        MessageBoxW(m_hWndMain, L"No document available to print!", L"Print Notice", MB_OK | MB_ICONWARNING);
        return;
    }

    PrintOptions opt;
    if (PDFPrinter::ShowPrintDialog(m_hWndMain, opt)) {
        PDFPrinter::ExecutePrint(m_hWndMain, opt);
    }
}

void PDFApp::ShowAboutDialog() {
    bool isDark = m_isDarkMode;
    HINSTANCE hInst = GetModuleHandleW(NULL);

    static bool s_aboutRegistered = false;
    if (!s_aboutRegistered) {
        WNDCLASSEXW wc = { sizeof(WNDCLASSEXW) };
        wc.lpfnWndProc = [](HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) -> LRESULT {
            bool isDark = PDFApp::Instance().IsDarkMode();
            switch (msg) {
            case WM_CREATE: {
                PDFApp::SetWindowTitlebarTheme(hWnd, isDark);
                PDFApp::ApplyUxThemeDarkMode(hWnd, isDark);
                return 0;
            }
            case WM_ERASEBKGND:
                return 1;
            case WM_PAINT: {
                PAINTSTRUCT ps;
                HDC hdc = BeginPaint(hWnd, &ps);
                RECT rc;
                GetClientRect(hWnd, &rc);
                HBRUSH hBg = CreateSolidBrush(isDark ? RGB(24, 24, 27) : RGB(248, 249, 250));
                FillRect(hdc, &rc, hBg);
                DeleteObject(hBg);

                // Draw App Icon centered
                HICON hIcon = (HICON)LoadImageW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, 48, 48, LR_DEFAULTCOLOR);
                if (hIcon) {
                    DrawIconEx(hdc, (rc.right - 48) / 2, 22, hIcon, 48, 48, 0, NULL, DI_NORMAL);
                    DestroyIcon(hIcon);
                }

                // Title: Feathr PDF
                HFONT hTitleFont = CreateFontW(22, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                    DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
                HFONT hOldFont = (HFONT)SelectObject(hdc, hTitleFont);
                SetBkMode(hdc, TRANSPARENT);
                SetTextColor(hdc, isDark ? RGB(244, 244, 245) : RGB(24, 24, 27));
                RECT rcTitle = { 0, 78, rc.right, 105 };
                DrawTextW(hdc, L"Feathr PDF", -1, &rcTitle, DT_CENTER | DT_SINGLELINE);

                // Author: by @h_nguynn0.
                HFONT hAuthorFont = CreateFontW(14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                    DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
                SelectObject(hdc, hAuthorFont);
                SetTextColor(hdc, isDark ? RGB(161, 161, 170) : RGB(100, 100, 105));
                RECT rcAuthor = { 0, 108, rc.right, 128 };
                DrawTextW(hdc, L"by @h_nguynn0.", -1, &rcAuthor, DT_CENTER | DT_SINGLELINE);

                // Subtitle / Description
                HFONT hDescFont = CreateFontW(14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                    DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
                SelectObject(hdc, hDescFont);
                SetTextColor(hdc, isDark ? RGB(161, 161, 170) : RGB(100, 100, 105));
                RECT rcDesc = { 20, 136, rc.right - 20, 200 };
                DrawTextW(hdc, L"Native Win32 PDF Reader & Annotation Editor\nPowered by Google PDFium & Direct2D GPU Acceleration\nLightweight, Instant Startup & Ultra-low Memory", -1, &rcDesc, DT_CENTER);

                SelectObject(hdc, hOldFont);
                DeleteObject(hTitleFont);
                DeleteObject(hAuthorFont);
                DeleteObject(hDescFont);

                EndPaint(hWnd, &ps);
                return 0;
            }
            case WM_DRAWITEM: {
                LPDRAWITEMSTRUCT dis = (LPDRAWITEMSTRUCT)lParam;
                if (!dis) break;
                HDC hdc = dis->hDC;
                RECT rc = dis->rcItem;
                bool isPressed = (dis->itemState & ODS_SELECTED) != 0;

                HBRUSH hDlgBg = CreateSolidBrush(isDark ? RGB(26, 26, 28) : RGB(244, 244, 245));
                FillRect(hdc, &rc, hDlgBg);
                DeleteObject(hDlgBg);

                COLORREF btnBg = isPressed ? RGB(29, 78, 216) : RGB(37, 99, 235);
                COLORREF borderCol = isPressed ? RGB(29, 78, 216) : RGB(59, 130, 246);
                HBRUSH hBr = CreateSolidBrush(btnBg);
                HPEN hPen = CreatePen(PS_SOLID, 1, borderCol);
                HBRUSH hOldBr = (HBRUSH)SelectObject(hdc, hBr);
                HPEN hOldPen = (HPEN)SelectObject(hdc, hPen);
                RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, 6, 6);
                SelectObject(hdc, hOldBr);
                SelectObject(hdc, hOldPen);
                DeleteObject(hBr);
                DeleteObject(hPen);

                SetBkMode(hdc, TRANSPARENT);
                SetTextColor(hdc, RGB(255, 255, 255));
                HFONT hBtnFont = CreateFontW(14, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                    DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
                HFONT hOldF = (HFONT)SelectObject(hdc, hBtnFont);
                DrawTextW(hdc, L"OK", -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                SelectObject(hdc, hOldF);
                DeleteObject(hBtnFont);
                return TRUE;
            }
            case WM_COMMAND: {
                if (LOWORD(wParam) == IDOK || LOWORD(wParam) == IDCANCEL) {
                    DestroyWindow(hWnd);
                    return 0;
                }
                break;
            }
            case WM_KEYDOWN: {
                if (wParam == VK_ESCAPE || wParam == VK_RETURN) {
                    DestroyWindow(hWnd);
                    return 0;
                }
                break;
            }
            case WM_CLOSE: {
                DestroyWindow(hWnd);
                return 0;
            }
            }
            return DefWindowProcW(hWnd, msg, wParam, lParam);
        };
        wc.hInstance = hInst;
        wc.lpszClassName = L"FeathrPDFAboutDlgClass";
        wc.hCursor = LoadCursor(NULL, IDC_ARROW);
        RegisterClassExW(&wc);
        s_aboutRegistered = true;
    }

    int dlgW = 380;
    int dlgH = 285;
    RECT rcParent;
    GetWindowRect(m_hWndMain, &rcParent);
    int posX = rcParent.left + (rcParent.right - rcParent.left - dlgW) / 2;
    int posY = rcParent.top + (rcParent.bottom - rcParent.top - dlgH) / 2;

    HWND hDlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME | WS_EX_TOPMOST,
        L"FeathrPDFAboutDlgClass",
        L"About Feathr PDF",
        WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
        posX, posY, dlgW, dlgH,
        m_hWndMain, NULL, hInst, NULL
    );

    if (!hDlg) return;

    HWND hBtnOk = CreateWindowW(L"BUTTON", L"OK", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | WS_TABSTOP,
        (dlgW - 100) / 2, 205, 100, 32, hDlg, (HMENU)IDOK, hInst, NULL);

    EnableWindow(m_hWndMain, FALSE);
    MSG msg;
    while (IsWindow(hDlg) && GetMessageW(&msg, NULL, 0, 0)) {
        if (!IsDialogMessageW(hDlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    EnableWindow(m_hWndMain, TRUE);
    SetForegroundWindow(m_hWndMain);
}

struct ResultDialogAction {
    std::wstring label;
    bool isPrimary;
    std::function<void()> onClick;
};

struct ResultDialogData {
    std::wstring message;
    std::vector<ResultDialogAction> actions;
    std::vector<HWND> btnHwnds;
    HFONT hFontNormal;
    HFONT hFontBold;
    bool isDark;
};

static LRESULT CALLBACK ResultDialogProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    ResultDialogData* d = (ResultDialogData*)GetWindowLongPtrW(hWnd, GWLP_USERDATA);

    switch (msg) {
    case WM_CREATE: {
        CREATESTRUCT* cs = (CREATESTRUCT*)lParam;
        d = (ResultDialogData*)cs->lpCreateParams;
        SetWindowLongPtrW(hWnd, GWLP_USERDATA, (LONG_PTR)d);

        d->isDark = PDFApp::Instance().IsDarkMode();
        PDFApp::SetWindowTitlebarTheme(hWnd, d->isDark);
        PDFApp::ApplyUxThemeDarkMode(hWnd, d->isDark);

        d->hFontNormal = CreateFontW(15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
        d->hFontBold = CreateFontW(14, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");

        RECT clientRc;
        GetClientRect(hWnd, &clientRc);

        int btnH = 32;
        int btnY = clientRc.bottom - btnH - 16;
        int gap = 10;
        int rightMargin = 20;

        HDC hdc = GetDC(hWnd);
        HFONT oldF = (HFONT)SelectObject(hdc, d->hFontBold);
        std::vector<int> btnWidths;
        int totalBtnsW = 0;
        for (const auto& act : d->actions) {
            SIZE sz;
            GetTextExtentPoint32W(hdc, act.label.c_str(), (int)act.label.length(), &sz);
            int w = std::max(80, (int)sz.cx + 28);
            btnWidths.push_back(w);
            totalBtnsW += w;
        }
        totalBtnsW += (int)(d->actions.size() - 1) * gap;
        SelectObject(hdc, oldF);
        ReleaseDC(hWnd, hdc);

        int curX = clientRc.right - rightMargin - totalBtnsW;
        for (size_t i = 0; i < d->actions.size(); ++i) {
            HWND hBtn = CreateWindowW(L"BUTTON", d->actions[i].label.c_str(),
                WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | WS_TABSTOP | (i == 0 ? WS_GROUP : 0),
                curX, btnY, btnWidths[i], btnH,
                hWnd, (HMENU)(UINT_PTR)(1000 + i), cs->hInstance, NULL);
            d->btnHwnds.push_back(hBtn);
            curX += btnWidths[i] + gap;
        }
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hWnd, &ps);
        RECT rc;
        GetClientRect(hWnd, &rc);

        HBRUSH hBg = CreateSolidBrush(d->isDark ? RGB(24, 24, 27) : RGB(248, 249, 250));
        FillRect(hdc, &rc, hBg);
        DeleteObject(hBg);

        HFONT hOldFont = (HFONT)SelectObject(hdc, d->hFontNormal);
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, d->isDark ? RGB(244, 244, 245) : RGB(24, 24, 27));

        RECT rcText = { 24, 20, rc.right - 24, rc.bottom - 56 };
        DrawTextW(hdc, d->message.c_str(), -1, &rcText, DT_LEFT | DT_WORDBREAK);

        SelectObject(hdc, hOldFont);
        EndPaint(hWnd, &ps);
        return 0;
    }

    case WM_DRAWITEM: {
        LPDRAWITEMSTRUCT dis = (LPDRAWITEMSTRUCT)lParam;
        if (!dis || !d) break;

        HDC hdc = dis->hDC;
        RECT rc = dis->rcItem;
        bool isPressed = (dis->itemState & ODS_SELECTED) != 0;

        HBRUSH hDlgBg = CreateSolidBrush(d->isDark ? RGB(26, 26, 28) : RGB(244, 244, 245));
        FillRect(hdc, &rc, hDlgBg);
        DeleteObject(hDlgBg);

        int actIdx = (int)dis->CtlID - 1000;
        bool isPrimary = (actIdx >= 0 && actIdx < (int)d->actions.size()) ? d->actions[actIdx].isPrimary : false;

        COLORREF btnBg, borderCol, textCol;
        if (isPrimary) {
            btnBg = isPressed ? RGB(29, 78, 216) : RGB(37, 99, 235);
            borderCol = isPressed ? RGB(29, 78, 216) : RGB(59, 130, 246);
            textCol = RGB(255, 255, 255);
        } else {
            if (d->isDark) {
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
        HBRUSH hOldBr = (HBRUSH)SelectObject(hdc, hBr);
        HPEN hOldPen = (HPEN)SelectObject(hdc, hPen);

        RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, 6, 6);

        SelectObject(hdc, hOldBr);
        SelectObject(hdc, hOldPen);
        DeleteObject(hBr);
        DeleteObject(hPen);

        WCHAR text[64] = {0};
        GetWindowTextW(dis->hwndItem, text, 64);
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, textCol);
        HFONT hOldFont = (HFONT)SelectObject(hdc, isPrimary ? d->hFontBold : d->hFontNormal);
        DrawTextW(hdc, text, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(hdc, hOldFont);
        return TRUE;
    }

    case WM_COMMAND: {
        int id = LOWORD(wParam);
        int actIdx = id - 1000;
        if (d && actIdx >= 0 && actIdx < (int)d->actions.size()) {
            auto fn = d->actions[actIdx].onClick;
            DestroyWindow(hWnd);
            if (fn) fn();
            return 0;
        }
        break;
    }

    case WM_KEYDOWN: {
        if (wParam == VK_ESCAPE) {
            DestroyWindow(hWnd);
            return 0;
        } else if (wParam == VK_RETURN) {
            if (d && !d->actions.empty()) {
                auto fn = d->actions[0].onClick;
                DestroyWindow(hWnd);
                if (fn) fn();
                return 0;
            }
        }
        break;
    }

    case WM_CLOSE: {
        DestroyWindow(hWnd);
        return 0;
    }

    case WM_DESTROY: {
        if (d) {
            if (d->hFontNormal) { DeleteObject(d->hFontNormal); d->hFontNormal = NULL; }
            if (d->hFontBold) { DeleteObject(d->hFontBold); d->hFontBold = NULL; }
        }
        return 0;
    }
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

// ===================================================================
// Ghost Popup (Toast Notification: frameless, auto-dismiss, themed)
// ===================================================================
struct GhostPopupData {
    std::wstring message;
    std::wstring subMessage;
    bool hasAction;
    std::wstring actionText;
    std::function<void()> onAction;
    HFONT hFontNormal;
    HFONT hFontSub;
    HFONT hFontBold;
    bool isDark;
    RECT btnRect;
    bool btnHover;
    bool btnPressed;
    bool trackingMouse;
    int durationMs;
};

static HWND s_hGhostWnd = NULL;
static HHOOK s_hGhostHook = NULL;
static GhostPopupData* s_pGhostData = NULL;

static LRESULT CALLBACK GhostMouseHookProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode >= 0 && s_hGhostWnd && IsWindow(s_hGhostWnd)) {
        if (wParam == WM_LBUTTONDOWN || wParam == WM_RBUTTONDOWN ||
            wParam == WM_NCLBUTTONDOWN || wParam == WM_NCRBUTTONDOWN) {
            MOUSEHOOKSTRUCT* mhs = (MOUSEHOOKSTRUCT*)lParam;
            // Allow clicking Maximize/Restore or Caption titlebar without dismissing the Ghost Popup
            if (wParam == WM_NCLBUTTONDOWN &&
                (mhs->wHitTestCode == HTMAXBUTTON || mhs->wHitTestCode == HTCAPTION)) {
                return CallNextHookEx(s_hGhostHook, nCode, wParam, lParam);
            }
            if (mhs->hwnd == s_hGhostWnd || IsChild(s_hGhostWnd, mhs->hwnd)) {
                return CallNextHookEx(s_hGhostHook, nCode, wParam, lParam);
            }
            RECT rc;
            GetWindowRect(s_hGhostWnd, &rc);
            if (!PtInRect(&rc, mhs->pt)) {
                HWND hGhost = s_hGhostWnd;
                s_hGhostWnd = NULL;
                DestroyWindow(hGhost);
            }
        }
    }
    return CallNextHookEx(s_hGhostHook, nCode, wParam, lParam);
}

static LRESULT CALLBACK GhostPopupWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    GhostPopupData* d = (GhostPopupData*)GetWindowLongPtrW(hWnd, GWLP_USERDATA);
    switch (msg) {
    case WM_CREATE: {
        CREATESTRUCT* cs = (CREATESTRUCT*)lParam;
        d = (GhostPopupData*)cs->lpCreateParams;
        SetWindowLongPtrW(hWnd, GWLP_USERDATA, (LONG_PTR)d);

        d->hFontNormal = CreateFontW(14, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
        d->hFontSub = CreateFontW(12, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
        d->hFontBold = CreateFontW(13, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");

        DWORD cornerPref = 3; // DWMWCP_ROUNDSMALL
        DwmSetWindowAttribute(hWnd, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &cornerPref, sizeof(cornerPref));

        RECT rcClient;
        GetClientRect(hWnd, &rcClient);
        int clientW = rcClient.right - rcClient.left;
        int clientH = rcClient.bottom - rcClient.top;

        if (d && d->hasAction) {
            int btnW = (d->actionText.length() > 8) ? 108 : 76;
            int btnH = 28;
            int btnX = clientW - btnW - 14;
            int btnY = (clientH - btnH) / 2;
            d->btnRect = { btnX, btnY, btnX + btnW, btnY + btnH };
        } else if (d) {
            d->btnRect = { 0, 0, 0, 0 };
        }

        int timerMs = (d && d->durationMs > 0) ? d->durationMs : 5000;
        SetTimer(hWnd, 9901, (UINT)timerMs, NULL);
        return 0;
    }

    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;

    case WM_SETCURSOR: {
        if (d && d->hasAction && LOWORD(lParam) == HTCLIENT) {
            POINT pt;
            GetCursorPos(&pt);
            ScreenToClient(hWnd, &pt);
            if (PtInRect(&d->btnRect, pt)) {
                SetCursor(LoadCursor(NULL, IDC_HAND));
                return TRUE;
            }
        }
        break;
    }

    case WM_MOUSEMOVE: {
        if (d && d->hasAction) {
            if (!d->trackingMouse) {
                TRACKMOUSEEVENT tme = { sizeof(TRACKMOUSEEVENT), TME_LEAVE, hWnd, 0 };
                if (TrackMouseEvent(&tme)) {
                    d->trackingMouse = true;
                }
            }
            POINT pt = { (short)LOWORD(lParam), (short)HIWORD(lParam) };
            bool hoverNow = PtInRect(&d->btnRect, pt) != FALSE;
            if (hoverNow != d->btnHover) {
                d->btnHover = hoverNow;
                InvalidateRect(hWnd, &d->btnRect, FALSE);
            }
        }
        return 0;
    }

    case WM_MOUSELEAVE: {
        if (d) {
            d->trackingMouse = false;
            if (d->btnHover) {
                d->btnHover = false;
                InvalidateRect(hWnd, &d->btnRect, FALSE);
            }
        }
        return 0;
    }

    case WM_LBUTTONDOWN: {
        if (d && d->hasAction) {
            POINT pt = { (short)LOWORD(lParam), (short)HIWORD(lParam) };
            if (PtInRect(&d->btnRect, pt)) {
                d->btnPressed = true;
                SetCapture(hWnd);
                InvalidateRect(hWnd, &d->btnRect, FALSE);
            }
        }
        return 0;
    }

    case WM_LBUTTONUP: {
        if (d && d->hasAction && d->btnPressed) {
            bool wasPressed = d->btnPressed;
            d->btnPressed = false;
            if (GetCapture() == hWnd) {
                ReleaseCapture();
            }
            POINT pt = { (short)LOWORD(lParam), (short)HIWORD(lParam) };
            if (wasPressed && PtInRect(&d->btnRect, pt)) {
                auto fn = d->onAction;
                s_hGhostWnd = NULL;
                DestroyWindow(hWnd);
                if (fn) fn();
                return 0;
            }
            InvalidateRect(hWnd, &d->btnRect, FALSE);
        }
        return 0;
    }

    case WM_CAPTURECHANGED: {
        if (d && d->btnPressed && (HWND)lParam != hWnd) {
            d->btnPressed = false;
            InvalidateRect(hWnd, &d->btnRect, FALSE);
        }
        return 0;
    }

    case WM_TIMER: {
        if (wParam == 9901) {
            KillTimer(hWnd, 9901);
            DestroyWindow(hWnd);
            return 0;
        }
        break;
    }

    case WM_COMMAND: {
        int id = LOWORD(wParam);
        if (id == 201 && d) {
            auto fn = d->onAction;
            s_hGhostWnd = NULL;
            DestroyWindow(hWnd);
            if (fn) fn();
            return 0;
        }
        break;
    }

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hWnd, &ps);
        RECT rc;
        GetClientRect(hWnd, &rc);

        COLORREF bgCol = (d && d->isDark) ? RGB(30, 30, 32) : RGB(244, 244, 245);
        COLORREF textCol = (d && d->isDark) ? RGB(244, 244, 245) : RGB(24, 24, 27);
        COLORREF subTextCol = (d && d->isDark) ? RGB(161, 161, 170) : RGB(113, 113, 122);

        // XÓA BỎ hoàn toàn các lệnh vẽ viền GDI (FrameRect, Rectangle, RoundRect).
        // Chỉ dùng FillRect tô phẳng toàn bộ nền bằng màu chủ đạo.
        HBRUSH hBr = CreateSolidBrush(bgCol);
        FillRect(hdc, &rc, hBr);
        DeleteObject(hBr);

        if (d) {
            SetBkMode(hdc, TRANSPARENT);
            int rightMargin = d->hasAction ? (((d->actionText.length() > 8) ? 108 : 76) + 24) : 16;
            bool hasSub = !d->subMessage.empty();

            if (!hasSub) {
                SetTextColor(hdc, textCol);
                HFONT hOldFont = (HFONT)SelectObject(hdc, d->hFontNormal);
                RECT rcText = rc;
                rcText.left += 16;
                rcText.right -= rightMargin;
                DrawTextW(hdc, d->message.c_str(), -1, &rcText,
                    DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                SelectObject(hdc, hOldFont);
            } else {
                HFONT hOldFont = (HFONT)SelectObject(hdc, d->hFontNormal);
                SetTextColor(hdc, textCol);
                RECT rcLine1 = rc;
                rcLine1.left += 16;
                rcLine1.right -= rightMargin;
                rcLine1.top += 10;
                rcLine1.bottom = rcLine1.top + 18;
                DrawTextW(hdc, d->message.c_str(), -1, &rcLine1,
                    DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

                SelectObject(hdc, d->hFontSub);
                SetTextColor(hdc, subTextCol);
                RECT rcLine2 = rc;
                rcLine2.left += 16;
                rcLine2.right -= rightMargin;
                rcLine2.top = rcLine1.bottom + 2;
                rcLine2.bottom = rc.bottom - 8;
                DrawTextW(hdc, d->subMessage.c_str(), -1, &rcLine2,
                    DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX | DT_PATH_ELLIPSIS);

                SelectObject(hdc, hOldFont);
            }

            if (d->hasAction) {
                COLORREF btnBg = d->btnPressed ? RGB(29, 78, 216) : (d->btnHover ? RGB(59, 130, 246) : RGB(37, 99, 235));
                COLORREF borderCol = d->btnPressed ? RGB(29, 78, 216) : RGB(59, 130, 246);

                HBRUSH hBtnBr = CreateSolidBrush(btnBg);
                HPEN hBtnPen = CreatePen(PS_SOLID, 1, borderCol);
                HBRUSH hOldBtnBr = (HBRUSH)SelectObject(hdc, hBtnBr);
                HPEN hOldBtnPen = (HPEN)SelectObject(hdc, hBtnPen);
                RoundRect(hdc, d->btnRect.left, d->btnRect.top, d->btnRect.right, d->btnRect.bottom, 6, 6);
                SelectObject(hdc, hOldBtnBr);
                SelectObject(hdc, hOldBtnPen);
                DeleteObject(hBtnBr);
                DeleteObject(hBtnPen);

                SetTextColor(hdc, RGB(255, 255, 255));
                HFONT hOldBtnFont = (HFONT)SelectObject(hdc, d->hFontBold);
                DrawTextW(hdc, d->actionText.c_str(), -1, &d->btnRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                SelectObject(hdc, hOldBtnFont);
            }
        }

        EndPaint(hWnd, &ps);
        return 0;
    }

    case WM_DESTROY: {
        if (s_hGhostHook) {
            UnhookWindowsHookEx(s_hGhostHook);
            s_hGhostHook = NULL;
        }
        if (d) {
            if (d->hFontNormal) DeleteObject(d->hFontNormal);
            if (d->hFontSub) DeleteObject(d->hFontSub);
            if (d->hFontBold) DeleteObject(d->hFontBold);
            delete d;
        }
        s_pGhostData = NULL;
        s_hGhostWnd = NULL;
        return 0;
    }
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

bool PDFApp::IsGhostPopupWindow(HWND hWnd) const {
    return hWnd && s_hGhostWnd && IsWindow(s_hGhostWnd) && (hWnd == s_hGhostWnd || IsChild(s_hGhostWnd, hWnd));
}

void PDFApp::DismissGhostPopup() {
    if (s_hGhostWnd && IsWindow(s_hGhostWnd)) {
        HWND old = s_hGhostWnd;
        s_hGhostWnd = NULL;
        DestroyWindow(old);
    }
}

void PDFApp::RepositionGhostPopup() {
    if (!s_hGhostWnd || !IsWindow(s_hGhostWnd) || !m_hWndMain || !IsWindow(m_hWndMain) || IsIconic(m_hWndMain)) {
        return;
    }
    RECT rcPopup;
    GetWindowRect(s_hGhostWnd, &rcPopup);
    int popupW = rcPopup.right - rcPopup.left;
    int popupH = rcPopup.bottom - rcPopup.top;

    RECT rcMain;
    GetClientRect(m_hWndMain, &rcMain);
    POINT ptBottomRight = { rcMain.right - 24, rcMain.bottom - 24 };
    ClientToScreen(m_hWndMain, &ptBottomRight);

    int posX = ptBottomRight.x - popupW;
    int posY = ptBottomRight.y - popupH;

    HMONITOR hMon = MonitorFromWindow(m_hWndMain, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = { sizeof(MONITORINFO) };
    if (GetMonitorInfoW(hMon, &mi)) {
        if (posX + popupW > mi.rcWork.right - 12) posX = mi.rcWork.right - 12 - popupW;
        if (posY + popupH > mi.rcWork.bottom - 12) posY = mi.rcWork.bottom - 12 - popupH;
        if (posX < mi.rcWork.left + 12) posX = mi.rcWork.left + 12;
        if (posY < mi.rcWork.top + 12) posY = mi.rcWork.top + 12;
    }

    SetWindowPos(s_hGhostWnd, HWND_TOP, posX, posY, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
    InvalidateRect(s_hGhostWnd, NULL, FALSE);
}

void PDFApp::ShowGhostPopup(const std::wstring& message, const std::wstring& subMessage, bool hasAction, const std::wstring& actionText, std::function<void()> onAction, int durationMs) {
    if (!m_hWndMain || !IsWindow(m_hWndMain) || IsIconic(m_hWndMain) || GetForegroundWindow() != m_hWndMain) {
        DismissGhostPopup();
        return;
    }

    DismissGhostPopup();

    HINSTANCE hInst = GetModuleHandleW(NULL);
    static bool s_registered = false;
    if (!s_registered) {
        WNDCLASSEXW wc = { sizeof(WNDCLASSEXW) };
        wc.lpfnWndProc = GhostPopupWndProc;
        wc.hInstance = hInst;
        wc.lpszClassName = L"FeathrPDFGhostPopup";
        wc.hCursor = LoadCursor(NULL, IDC_ARROW);
        RegisterClassExW(&wc);
        s_registered = true;
    }

    s_pGhostData = new GhostPopupData();
    s_pGhostData->message = message;
    s_pGhostData->subMessage = subMessage;
    s_pGhostData->hasAction = hasAction;
    s_pGhostData->actionText = actionText;
    s_pGhostData->onAction = onAction;
    s_pGhostData->hFontNormal = NULL;
    s_pGhostData->hFontSub = NULL;
    s_pGhostData->hFontBold = NULL;
    s_pGhostData->isDark = IsDarkMode();
    s_pGhostData->btnRect = { 0, 0, 0, 0 };
    s_pGhostData->btnHover = false;
    s_pGhostData->btnPressed = false;
    s_pGhostData->trackingMouse = false;
    s_pGhostData->durationMs = (durationMs > 0) ? durationMs : 5000;

    HDC hdc = GetDC(m_hWndMain);
    HFONT hMeasureFont = CreateFontW(14, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    HFONT hOld = (HFONT)SelectObject(hdc, hMeasureFont);
    SIZE szText;
    GetTextExtentPoint32W(hdc, message.c_str(), (int)message.length(), &szText);

    SIZE szSub = { 0, 0 };
    if (!subMessage.empty()) {
        GetTextExtentPoint32W(hdc, subMessage.c_str(), (int)subMessage.length(), &szSub);
    }
    SelectObject(hdc, hOld);
    DeleteObject(hMeasureFont);
    ReleaseDC(m_hWndMain, hdc);

    int btnWidth = hasAction ? ((actionText.length() > 8) ? 108 : 76) : 0;
    int maxTextW = (std::max)(szText.cx, szSub.cx);
    int popupW = maxTextW + 36;
    if (hasAction) popupW += btnWidth + 18;
    if (popupW < 300) popupW = 300;
    if (popupW > 560) popupW = 560;

    bool hasSub = !subMessage.empty();
    int popupH = hasSub ? 58 : 46;

    RECT rcMain;
    GetClientRect(m_hWndMain, &rcMain);
    POINT ptBottomRight = { rcMain.right - 24, rcMain.bottom - 24 };
    ClientToScreen(m_hWndMain, &ptBottomRight);

    int posX = ptBottomRight.x - popupW;
    int posY = ptBottomRight.y - popupH;

    // In-App Only: No WS_EX_TOPMOST! Owned by m_hWndMain (hWndParent = m_hWndMain)
    s_hGhostWnd = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        L"FeathrPDFGhostPopup",
        L"",
        WS_POPUP | WS_VISIBLE,
        posX, posY, popupW, popupH,
        m_hWndMain, NULL, hInst, s_pGhostData
    );

    if (s_hGhostWnd) {
        DWORD cornerPref = 3; // DWMWCP_ROUNDSMALL
        DwmSetWindowAttribute(s_hGhostWnd, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &cornerPref, sizeof(cornerPref));
        SetWindowPos(s_hGhostWnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        s_hGhostHook = SetWindowsHookExW(WH_MOUSE, GhostMouseHookProc, NULL, GetCurrentThreadId());
    }
}

static void ShowCustomResultDialog(HWND hWndParent, const std::wstring& title, const std::wstring& message, const std::vector<ResultDialogAction>& actions, int dlgWidth = 470, int dlgHeight = 180) {
    HINSTANCE hInst = GetModuleHandleW(NULL);
    static bool s_resRegistered = false;
    if (!s_resRegistered) {
        WNDCLASSEXW wc = { sizeof(WNDCLASSEXW) };
        wc.lpfnWndProc = ResultDialogProc;
        wc.hInstance = hInst;
        wc.lpszClassName = L"FeathrPDFResultDlgClass";
        wc.hCursor = LoadCursor(NULL, IDC_ARROW);
        RegisterClassExW(&wc);
        s_resRegistered = true;
    }

    RECT rcParent;
    GetWindowRect(hWndParent, &rcParent);
    int posX = rcParent.left + (rcParent.right - rcParent.left - dlgWidth) / 2;
    int posY = rcParent.top + (rcParent.bottom - rcParent.top - dlgHeight) / 2;

    ResultDialogData data;
    data.message = message;
    data.actions = actions;
    data.hFontNormal = NULL;
    data.hFontBold = NULL;
    data.isDark = PDFApp::Instance().IsDarkMode();

    HWND hDlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME | WS_EX_TOPMOST,
        L"FeathrPDFResultDlgClass",
        title.c_str(),
        WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
        posX, posY, dlgWidth, dlgHeight,
        hWndParent, NULL, hInst, &data
    );

    if (!hDlg) return;

    EnableWindow(hWndParent, FALSE);
    MSG msg;
    while (IsWindow(hDlg) && GetMessageW(&msg, NULL, 0, 0)) {
        if (!IsDialogMessageW(hDlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    EnableWindow(hWndParent, TRUE);
    SetForegroundWindow(hWndParent);
}

void PDFApp::ShowExtractedPdfDialog(int pageCount, const std::wstring& filePath, const std::wstring& fileName) {
    std::wstring pageStr = (pageCount == 1) ? L"page" : L"pages";
    std::wstring msg = L"Extracted successfully " + std::to_wstring(pageCount) + L" " + pageStr + L" into " + fileName;

    std::vector<ResultDialogAction> actions = {
        { L"Open extracted PDF", true, [filePath]() {
            ShellExecuteW(NULL, L"open", filePath.c_str(), NULL, NULL, SW_SHOWNORMAL);
        }},
        { L"Open directory", false, [filePath]() {
            OpenInExplorer(filePath, true);
        }},
        { L"Close", false, []() {} }
    };

    ShowCustomResultDialog(m_hWndMain, L"Extracted", msg, actions, 490, 175);
}

void PDFApp::ShowExtractedJpgSingleDialog(const std::wstring& filePath) {
    size_t lastSlash = filePath.find_last_of(L"\\/");
    std::wstring fileName = (lastSlash != std::wstring::npos) ? filePath.substr(lastSlash + 1) : filePath;
    std::wstring msg = L"Extracted successfully 1 page into " + fileName + L"\n\nDo you want to see the image right away?";

    std::vector<ResultDialogAction> actions = {
        { L"Yes", true, [filePath]() {
            ShellExecuteW(NULL, L"open", filePath.c_str(), NULL, NULL, SW_SHOWNORMAL);
        }},
        { L"Open directory", false, [filePath]() {
            OpenInExplorer(filePath, true);
        }},
        { L"No", false, []() {} }
    };

    ShowCustomResultDialog(m_hWndMain, L"Extracted", msg, actions, 480, 185);
}

void PDFApp::ShowExtractedJpgMultiDialog(int pageCount, const std::wstring& folderPath) {
    std::wstring msg = L"Extracted successfully " + std::to_wstring(pageCount) + L" pages into folder:\n" + folderPath + L"\n\nDo you want to open where the image saved?";

    std::vector<ResultDialogAction> actions = {
        { L"Yes", true, [folderPath]() {
            ShellExecuteW(NULL, L"open", folderPath.c_str(), NULL, NULL, SW_SHOWNORMAL);
        }},
        { L"No", false, []() {} }
    };

    ShowCustomResultDialog(m_hWndMain, L"Extracted", msg, actions, 510, 200);
}
