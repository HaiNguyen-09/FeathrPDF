#pragma once

#include <windows.h>
#include <string>
#include <vector>
#include <cstdint>

// Safe bounds for persisted / restored zoom levels (25% .. 500%).
// Values outside this range are clamped instead of being trusted, so a corrupt
// or stale session file can never force an absurd layout allocation.
constexpr float SESSION_ZOOM_MIN = 0.25f;
constexpr float SESSION_ZOOM_MAX = 5.0f;

struct SessionItem {
    std::wstring filePath;
    int lastPage = 1;       // 1-based page number
    int scrollX = 0;        // Horizontal scroll offset (device pixels)
    int scrollY = 0;        // Vertical scroll offset (device pixels)
    float zoom = 1.0f;      // Current zoom factor
    uint64_t timestamp = 0; // Unix timestamp in seconds
};

class SessionHistory {
public:
    static SessionHistory& Instance() {
        static SessionHistory inst;
        return inst;
    }

    SessionHistory();
    ~SessionHistory();

    void Load();
    void Save();

    bool GetSession(const std::wstring& filePath, SessionItem& outItem) const;
    void SaveSession(const std::wstring& filePath, int lastPage, int scrollX, int scrollY, float zoom);
    void RemoveSession(const std::wstring& filePath);
    void ClearAll();

    bool IsDarkMode() const { return m_isDarkMode; }
    void SetDarkMode(bool dark) { m_isDarkMode = dark; Save(); }

    bool IsHighlightEverywhere() const { return m_highlightEverywhere; }
    void SetHighlightEverywhere(bool val) { m_highlightEverywhere = val; Save(); }

    bool IsFreeFormHighlight() const { return m_freeFormHighlight; }
    void SetFreeFormHighlight(bool val) { m_freeFormHighlight = val; Save(); }

    int GetSidebarWidth() const { return m_sidebarWidth; }
    void SetSidebarWidth(int width) { m_sidebarWidth = width; Save(); }

    const std::vector<SessionItem>& GetRecentList() const { return m_items; }

private:
    std::wstring GetIniPath() const;
    std::vector<SessionItem> m_items;
    bool m_isDarkMode = false;
    bool m_highlightEverywhere = false;
    bool m_freeFormHighlight = false;
    int m_sidebarWidth = 220;
    static const size_t MAX_HISTORY_ITEMS = 100;
};
