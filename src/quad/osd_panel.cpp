// The performance overlay's card (osd.h), drawn with GDI like the settings panel (menu_panel.cpp), in
// macOS's dark HUD style: a rounded translucent card, grey labels, white values and the system colours
// for state.
#include <algorithm>
#include <cmath>

#include <windows.h>

#include "osd.h"
#include "../lang.h"
#include "showcase.h"

namespace simqvfr {
namespace {

// sRGB colours, 0xRRGGBB (the swapchain is _SRGB).
constexpr uint32_t kCard = 0x1c1c1e, kPrimary = 0xf5f5f7, kSecondary = 0x98989d, kSeparator = 0x38383a,
                   kTrack = 0x2c2c2e, kGreen = 0x30d158, kYellow = 0xffd60a, kRed = 0xff453a;
constexpr uint8_t kCardAlpha = 0xd9;
constexpr int kRadius = 32, kMargin = 36;

COLORREF gdi(uint32_t rgb) { return RGB((rgb >> 16) & 0xff, (rgb >> 8) & 0xff, rgb & 0xff); }

uint32_t mix(uint32_t a, uint32_t b, double t) {  // a towards b by t
    uint32_t out = 0;
    for (int shift : {0, 8, 16}) {
        const double x = ((a >> shift) & 0xff) * (1 - t) + ((b >> shift) & 0xff) * t;
        out |= static_cast<uint32_t>(std::lround(x)) << shift;
    }
    return out;
}

// Numbers stay white unless something needs a look; badges show every state.
uint32_t tone_colour(OsdTone tone, bool pill) {
    switch (tone) {
    case OsdTone::Good: return pill ? kGreen : kPrimary;
    case OsdTone::Warn: return kYellow;
    case OsdTone::Bad: return kRed;
    default: return kPrimary;
    }
}

void fill(HDC dc, int left, int top, int right, int bottom, uint32_t rgb) {
    const RECT r{left, top, right, bottom};
    HBRUSH brush = CreateSolidBrush(gdi(rgb));
    FillRect(dc, &r, brush);
    DeleteObject(brush);
}

void rounded(HDC dc, int left, int top, int right, int bottom, int radius, uint32_t rgb) {
    HBRUSH brush = CreateSolidBrush(gdi(rgb));
    HPEN pen = CreatePen(PS_SOLID, 1, gdi(rgb));
    HGDIOBJ oldBrush = SelectObject(dc, brush), oldPen = SelectObject(dc, pen);
    RoundRect(dc, left, top, right, bottom, radius, radius);
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(brush);
    DeleteObject(pen);
}

int text(HDC dc, HFONT font, const std::wstring& s, int left, int top, int right, int bottom, uint32_t rgb, UINT align) {
    SelectObject(dc, font);
    SetTextColor(dc, gdi(rgb));
    RECT r{left, top, right, bottom};
    DrawTextW(dc, s.c_str(), static_cast<int>(s.size()), &r, align | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
    SIZE size{};
    GetTextExtentPoint32W(dc, s.c_str(), static_cast<int>(s.size()), &size);
    return size.cx;
}

// The card's alpha at a pixel: kCardAlpha inside the rounded rectangle (width x height, corners of `radius`),
// antialiased at its corners.
uint8_t card_alpha(int x, int y, int width = kOsdWidth, int height = kOsdHeight, int radius = kRadius) {
    return static_cast<uint8_t>(std::lround(kCardAlpha * panel_corner_coverage(x, y, width, height, radius)));
}

// sRGB byte -> linear, and linear -> sRGB byte.
double srgb_to_linear(int v) {
    const double c = v / 255.0;
    return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4);
}
uint8_t linear_to_srgb(double l) {
    const double c = l <= 0.0031308 ? l * 12.92 : 1.055 * std::pow(l, 1 / 2.4) - 0.055;
    return static_cast<uint8_t>(std::lround(std::clamp(c, 0.0, 1.0) * 255));
}

// premultiplied[alpha][value]: an sRGB channel value times alpha in linear light, encoded sRGB again.
struct PremultiplyTable {
    uint8_t v[256][256];
    PremultiplyTable() {
        for (int a = 0; a < 256; ++a)
            for (int c = 0; c < 256; ++c)
                v[a][c] = a == 255 ? static_cast<uint8_t>(c) : linear_to_srgb(srgb_to_linear(c) * a / 255.0);
    }
};

}  // namespace

double panel_corner_coverage(int x, int y, int width, int height, int radius) {
    const double cx = std::clamp(x + 0.5, static_cast<double>(radius), static_cast<double>(width - radius));
    const double cy = std::clamp(y + 0.5, static_cast<double>(radius), static_cast<double>(height - radius));
    const double d = std::hypot(x + 0.5 - cx, y + 0.5 - cy);
    return std::clamp(radius + 0.5 - d, 0.0, 1.0);
}

uint32_t panel_rgba(uint32_t gdi, uint8_t alpha) {
    static const PremultiplyTable table;  // built once (thread-safe), 64 KB
    const uint8_t* t = table.v[alpha];
    return t[(gdi >> 16) & 0xff] | (static_cast<uint32_t>(t[(gdi >> 8) & 0xff]) << 8) |
           (static_cast<uint32_t>(t[gdi & 0xff]) << 16) | (static_cast<uint32_t>(alpha) << 24);
}

std::vector<uint32_t> draw_osd_panel(const OsdSummary& summary, const std::vector<OsdFrame>& history,
                                     const std::vector<OsdTile>& tiles, const std::vector<OsdRow>& rows,
                                     const OsdRow& badge, const std::wstring& clock) {
    std::vector<uint32_t> out(static_cast<size_t>(kOsdWidth) * kOsdHeight, 0);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = kOsdWidth;
    bi.bmiHeader.biHeight = -kOsdHeight;  // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bitmap = dc ? CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
    if (!bitmap || !bits) {
        if (dc)
            DeleteDC(dc);
        return out;
    }
    HGDIOBJ previous = SelectObject(dc, bitmap);
    const auto font = [](int height, int weight) {  // grey-scale antialiasing, as the settings panel
        return CreateFontW(-height, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    };
    HFONT labelFont = font(21, FW_NORMAL), bigFont = font(58, FW_SEMIBOLD), unitFont = font(24, FW_NORMAL),
          detailFont = font(21, FW_NORMAL), valueFont = font(25, FW_SEMIBOLD), badgeFont = font(20, FW_SEMIBOLD);
    SetBkMode(dc, TRANSPARENT);
    fill(dc, 0, 0, kOsdWidth, kOsdHeight, kCard);

    // The tiles: a grey label, a large number with its unit, and a coloured line under it; hairlines
    // between them.
    const int tileTop = 24, tileWidth = (kOsdWidth - 2 * kMargin) / std::max<int>(1, static_cast<int>(tiles.size()));
    for (size_t i = 0; i < tiles.size(); ++i) {
        const OsdTile& tile = tiles[i];
        const int left = kMargin + static_cast<int>(i) * tileWidth + (i ? 24 : 0), right = kMargin + (static_cast<int>(i) + 1) * tileWidth;
        if (i)
            fill(dc, left - 24, tileTop + 8, left - 23, tileTop + 120, kSeparator);
        text(dc, labelFont, tile.label, left, tileTop, right, tileTop + 26, kSecondary, DT_LEFT);
        const uint32_t valueColour = tile.tone == OsdTone::Bad ? kRed : kPrimary;
        const int valueWidth = text(dc, bigFont, tile.value, left, tileTop + 26, right, tileTop + 98, valueColour, DT_LEFT);
        if (!tile.unit.empty())
            text(dc, unitFont, tile.unit, left + valueWidth + 6, tileTop + 50, right, tileTop + 92, kSecondary, DT_LEFT);
        const uint32_t detailColour = tile.tone == OsdTone::Neutral ? kSecondary : tone_colour(tile.tone, true);
        text(dc, detailFont, tile.detail, left, tileTop + 98, right, tileTop + 126, detailColour, DT_LEFT);
    }

    // The badge: a pill at the right end of the CPU tile's label row (the third tile: its label, "CPU", is short; the
    // GPU's can be long).
    if (!badge.value.empty() && !tiles.empty()) {
        SelectObject(dc, badgeFont);
        SIZE size{};
        GetTextExtentPoint32W(dc, badge.value.c_str(), static_cast<int>(badge.value.size()), &size);
        const int tile = (std::min)(2, static_cast<int>(tiles.size()) - 1);
        // Inside its tile: a longer language's badge is cut with an ellipsis rather than run into the tile before.
        const int tileLeft = kMargin + tile * tileWidth + (tile ? 24 : 0);
        const int right = kMargin + (tile + 1) * tileWidth - 20,
                  left = std::max(tileLeft, right - static_cast<int>(size.cx) - 24);
        const int top = tileTop - 4, bottom = tileTop + 28;
        const uint32_t colour = tone_colour(badge.tone, true);
        rounded(dc, left, top, right, bottom, bottom - top, badge.tone == OsdTone::Neutral ? kTrack : mix(kCard, colour, 0.22));
        text(dc, badgeFont, badge.value, left + 12, top, right - 12, bottom, badge.tone == OsdTone::Neutral ? kSecondary : colour,
             DT_CENTER);
    }

    // Frame times, newest on the right: one bar per frame, its height the frame time, its colour what the headset
    // showed (green on its refresh, yellow one refresh missed, red more: osd_refreshes), and the budget as a line.
    // The scale is two budgets (or the slowest frame).
    // The clock, if any, at its right end in the cells' value font, grey; the graph stops short of it.
    const int graphTop = tileTop + 142, graphBottom = graphTop + 60, graphLeft = kMargin;
    int graphRight = kOsdWidth - kMargin;
    if (!clock.empty()) {
        SelectObject(dc, valueFont);
        SIZE size{};
        GetTextExtentPoint32W(dc, clock.c_str(), static_cast<int>(clock.size()), &size);
        text(dc, valueFont, clock, graphRight - static_cast<int>(size.cx), graphTop, graphRight, graphBottom, kSecondary,
             DT_RIGHT);
        graphRight -= static_cast<int>(size.cx) + 20;
    }
    rounded(dc, graphLeft, graphTop, graphRight, graphBottom, 14, kTrack);
    if (!history.empty()) {
        double slowest = 0;
        for (const OsdFrame& f : history)
            slowest = std::max(slowest, f.intervalMs);
        const double scale = std::max(summary.budgetMs > 0 ? 2 * summary.budgetMs : 0.0, slowest);
        const int inner = graphRight - graphLeft - 16, height = graphBottom - graphTop - 12;
        const size_t n = history.size();
        for (size_t i = 0; i < n && scale > 0; ++i) {
            const int left = graphLeft + 8 + static_cast<int>(inner * i / n);
            const int right = std::max(left + 1, graphLeft + 8 + static_cast<int>(inner * (i + 1) / n) - 1);
            const int h = std::max(2, static_cast<int>(height * std::min(1.0, history[i].intervalMs / scale)));
            const int refreshes = osd_refreshes(history[i], summary.budgetMs, summary.multiplier);
            const uint32_t colour = refreshes <= 1 ? kGreen : refreshes == 2 ? kYellow : kRed;
            fill(dc, left, graphBottom - 6 - h, right, graphBottom - 6, mix(kTrack, colour, 0.8));
            if (history[i].changed)  // a settings change: a full-height tick, to line a step up with what followed
                fill(dc, left, graphTop + 4, left + 3, graphBottom - 4, kPrimary);
        }
        if (summary.budgetMs > 0 && scale > 0) {
            const int line = graphBottom - 6 - static_cast<int>(height * summary.budgetMs / scale);
            fill(dc, graphLeft + 8, line, graphRight - 8, line + 2, mix(kTrack, kPrimary, 0.45));
        }
    }

    // The cells: three columns, a grey label over a white value (or a badge for a state, and a meter
    // beside VRAM's).
    const int cellTop = graphBottom + 18, cellHeight = 76, cellWidth = (kOsdWidth - 2 * kMargin) / 3;
    for (size_t i = 0; i < rows.size(); ++i) {
        const OsdRow& row = rows[i];
        const int left = kMargin + static_cast<int>(i % 3) * cellWidth, right = left + cellWidth - 24;
        const int top = cellTop + static_cast<int>(i / 3) * cellHeight;
        text(dc, labelFont, row.label, left, top, right, top + 26, kSecondary, DT_LEFT);
        const int valueTop = top + 28, valueBottom = top + 64;
        const uint32_t colour = tone_colour(row.tone, row.pill);
        if (row.pill) {
            SelectObject(dc, valueFont);
            SIZE size{};
            GetTextExtentPoint32W(dc, row.value.c_str(), static_cast<int>(row.value.size()), &size);
            const int pillRight = std::min(right, left + static_cast<int>(size.cx) + 28);
            rounded(dc, left, valueTop + 2, pillRight, valueBottom - 2, valueBottom - valueTop - 4,
                    row.tone == OsdTone::Neutral ? kTrack : mix(kCard, colour, 0.22));
            text(dc, valueFont, row.value, left + 14, valueTop, pillRight - 14, valueBottom,
                 row.tone == OsdTone::Neutral ? kSecondary : colour, DT_LEFT);
        } else {
            const int valueWidth = text(dc, valueFont, row.value, left, valueTop, right, valueBottom,
                                        row.tone == OsdTone::Neutral ? kPrimary : colour, DT_LEFT);
            if (row.meter >= 0) {  // after the value
                const int meterLeft = left + valueWidth + 16;
                if (right - meterLeft > 40) {
                    const int mid = (valueTop + valueBottom) / 2;
                    rounded(dc, meterLeft, mid - 5, right, mid + 5, 10, kTrack);
                    rounded(dc, meterLeft, mid - 5, meterLeft + std::max(10, static_cast<int>((right - meterLeft) * row.meter)),
                            mid + 5, 10, tone_colour(row.tone, true));
                }
            }
        }
    }
    GdiFlush();
    // GDI writes BGRx; the swapchain wants RGBA with the card's alpha, premultiplied.
    const auto* src = static_cast<const uint32_t*>(bits);
    for (int py = 0; py < kOsdHeight; ++py)
        for (int px = 0; px < kOsdWidth; ++px) {
            const size_t i = static_cast<size_t>(py) * kOsdWidth + px;
            out[i] = panel_rgba(src[i], card_alpha(px, py));
        }
    SelectObject(dc, previous);
    for (HFONT f : {labelFont, bigFont, unitFont, detailFont, valueFont, badgeFont})
        DeleteObject(f);
    DeleteObject(bitmap);
    DeleteDC(dc);
    return out;
}

std::vector<uint32_t> draw_osd_compact_panel(const std::vector<OsdTile>& tiles, const std::wstring& clock) {
    constexpr int kW = kOsdCompactWidth, kH = kOsdCompactHeight, kCompactRadius = 28, kCompactMargin = 28;
    std::vector<uint32_t> out(static_cast<size_t>(kW) * kH, 0);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = kW;
    bi.bmiHeader.biHeight = -kH;  // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bitmap = dc ? CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
    if (!bitmap || !bits) {
        if (dc)
            DeleteDC(dc);
        return out;
    }
    HGDIOBJ previous = SelectObject(dc, bitmap);
    const auto font = [](int height, int weight) {
        return CreateFontW(-height, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    };
    HFONT labelFont = font(21, FW_NORMAL), bigFont = font(58, FW_SEMIBOLD), unitFont = font(24, FW_NORMAL),
          clockFont = font(25, FW_SEMIBOLD);
    SetBkMode(dc, TRANSPARENT);
    fill(dc, 0, 0, kW, kH, kCard);
    // The clock at the right end, grey, as on the full card's graph row; the tiles share what is left.
    int right = kW - kCompactMargin;
    if (!clock.empty()) {
        SelectObject(dc, clockFont);
        SIZE size{};
        GetTextExtentPoint32W(dc, clock.c_str(), static_cast<int>(clock.size()), &size);
        text(dc, clockFont, clock, right - static_cast<int>(size.cx), 0, right, kH, kSecondary, DT_RIGHT);
        right -= static_cast<int>(size.cx) + 24;
        fill(dc, right, 24, right + 1, kH - 24, kSeparator);
        right -= 20;
    }
    const int n = std::max<int>(1, static_cast<int>(tiles.size())), tileWidth = (right - kCompactMargin) / n;
    for (size_t i = 0; i < tiles.size(); ++i) {
        const OsdTile& tile = tiles[i];
        const int left = kCompactMargin + static_cast<int>(i) * tileWidth + (i ? 20 : 0),
                  tileRight = kCompactMargin + (static_cast<int>(i) + 1) * tileWidth;
        if (i)
            fill(dc, left - 20, 24, left - 19, kH - 24, kSeparator);
        text(dc, labelFont, tile.label, left, 12, tileRight, 38, kSecondary, DT_LEFT);
        // The number in its tone's colour (white while neutral), as the full card's badges colour a state.
        const int valueWidth = text(dc, bigFont, tile.value, left, 38, tileRight, 112, tone_colour(tile.tone, true), DT_LEFT);
        if (!tile.unit.empty())
            text(dc, unitFont, tile.unit, left + valueWidth + 6, 62, tileRight, 106, kSecondary, DT_LEFT);
    }
    GdiFlush();
    const auto* src = static_cast<const uint32_t*>(bits);
    for (int py = 0; py < kH; ++py)
        for (int px = 0; px < kW; ++px) {
            const size_t i = static_cast<size_t>(py) * kW + px;
            out[i] = panel_rgba(src[i], card_alpha(px, py, kW, kH, kCompactRadius));
        }
    SelectObject(dc, previous);
    for (HFONT f : {labelFont, bigFont, unitFont, clockFont})
        DeleteObject(f);
    DeleteObject(bitmap);
    DeleteDC(dc);
    return out;
}

std::vector<uint32_t> draw_ab_panel(const AbHeading& heading, const std::vector<AbLine>& lines) {
    std::vector<uint32_t> out(static_cast<size_t>(kOsdWidth) * kOsdHeight, 0);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = kOsdWidth;
    bi.bmiHeader.biHeight = -kOsdHeight;  // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bitmap = dc ? CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
    if (!bitmap || !bits) {
        if (dc)
            DeleteDC(dc);
        return out;
    }
    HGDIOBJ previous = SelectObject(dc, bitmap);
    const auto font = [](int height, int weight) {
        return CreateFontW(-height, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    };
    HFONT titleFont = font(32, FW_SEMIBOLD), labelFont = font(21, FW_NORMAL), valueFont = font(26, FW_SEMIBOLD),
          badgeFont = font(22, FW_SEMIBOLD);
    SetBkMode(dc, TRANSPARENT);
    fill(dc, 0, 0, kOsdWidth, kOsdHeight, kCard);

    // The title, and a pill on the right: the side showing now (yellow while its first frames settle).
    text(dc, titleFont, L"Stock vs " + heading.qvfrName, kMargin, 22, kOsdWidth / 2 + 120, 66, kPrimary, DT_LEFT);
    {
        const std::wstring now = std::wstring(L"Now: ") + (heading.stockNow ? L"Stock" : heading.qvfrName) +
                                 (heading.settling ? L" | settling" : L"");
        SelectObject(dc, badgeFont);
        SIZE size{};
        GetTextExtentPoint32W(dc, now.c_str(), static_cast<int>(now.size()), &size);
        const int right = kOsdWidth - kMargin, left = right - static_cast<int>(size.cx) - 32, top = 26, bottom = 62;
        const uint32_t colour = heading.settling ? kYellow : heading.stockNow ? kSecondary : kGreen;
        rounded(dc, left, top, right, bottom, bottom - top, mix(kCard, colour, 0.22));
        text(dc, badgeFont, now, left + 16, top, right - 16, bottom, colour, DT_CENTER);
    }

    // The columns: label, Stock, QVFR, the difference; each side's heading with its seconds sampled.
    const int labelLeft = kMargin, stockLeft = 316, qvfrLeft = 530, deltaLeft = 744, right = kOsdWidth - kMargin;
    const auto seconds = [](double s) {
        if (s <= 0)
            return std::wstring(L"no frames yet");
        const int whole = static_cast<int>(std::lround(s));
        return whole >= 60 ? std::to_wstring(whole / 60) + L" min " + std::to_wstring(whole % 60) + L" s"
                           : std::to_wstring(whole) + L" s";
    };
    const int headTop = 80, headBottom = 132;
    text(dc, labelFont, L"Stock", stockLeft, headTop, qvfrLeft - 12, headTop + 26, kSecondary, DT_LEFT);
    text(dc, labelFont, seconds(heading.stockSeconds), stockLeft, headTop + 24, qvfrLeft - 12, headBottom, kSecondary, DT_LEFT);
    text(dc, labelFont, heading.qvfrName, qvfrLeft, headTop, deltaLeft - 12, headTop + 26, kSecondary, DT_LEFT);
    text(dc, labelFont, seconds(heading.qvfrSeconds), qvfrLeft, headTop + 24, deltaLeft - 12, headBottom, kSecondary, DT_LEFT);
    text(dc, labelFont, L"Difference", deltaLeft, headTop, right, headTop + 26, kSecondary, DT_LEFT);
    fill(dc, kMargin, headBottom + 6, right, headBottom + 7, kSeparator);

    const int rowTop = headBottom + 14, rowHeight = std::min(46, (kOsdHeight - 24 - rowTop) / std::max<int>(1, static_cast<int>(lines.size())));
    for (size_t i = 0; i < lines.size(); ++i) {
        const AbLine& line = lines[i];
        const int top = rowTop + static_cast<int>(i) * rowHeight, bottom = top + rowHeight;
        if (i % 2)  // every other row on a faint band, so the eye follows it across
            rounded(dc, kMargin - 12, top + 2, right + 12, bottom - 2, 14, mix(kCard, kTrack, 0.6));
        text(dc, labelFont, line.label, labelLeft, top, stockLeft - 12, bottom, kSecondary, DT_LEFT);
        text(dc, valueFont, line.stock, stockLeft, top, qvfrLeft - 12, bottom, kPrimary, DT_LEFT);
        text(dc, valueFont, line.qvfr, qvfrLeft, top, deltaLeft - 12, bottom, kPrimary, DT_LEFT);
        const uint32_t colour = line.tone == OsdTone::Good ? kGreen : line.tone == OsdTone::Neutral ? kPrimary : tone_colour(line.tone, true);
        text(dc, valueFont, line.delta, deltaLeft, top, right, bottom, colour, DT_LEFT);
    }
    GdiFlush();
    const auto* src = static_cast<const uint32_t*>(bits);
    for (int py = 0; py < kOsdHeight; ++py)
        for (int px = 0; px < kOsdWidth; ++px) {
            const size_t i = static_cast<size_t>(py) * kOsdWidth + px;
            out[i] = panel_rgba(src[i], card_alpha(px, py));
        }
    SelectObject(dc, previous);
    for (HFONT f : {titleFont, labelFont, valueFont, badgeFont})
        DeleteObject(f);
    DeleteObject(bitmap);
    DeleteDC(dc);
    return out;
}

std::vector<uint32_t> draw_clock_panel(const std::wstring& time) {
    constexpr int kClockRadius = 28;
    std::vector<uint32_t> out(static_cast<size_t>(kClockWidth) * kClockHeight, 0);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = kClockWidth;
    bi.bmiHeader.biHeight = -kClockHeight;  // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bitmap = dc ? CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
    if (!bitmap || !bits) {
        if (dc)
            DeleteDC(dc);
        return out;
    }
    HGDIOBJ previous = SelectObject(dc, bitmap);
    HFONT timeFont = CreateFontW(-64, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                 CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    SetBkMode(dc, TRANSPARENT);
    fill(dc, 0, 0, kClockWidth, kClockHeight, kCard);
    text(dc, timeFont, time, 16, 0, kClockWidth - 16, kClockHeight, kPrimary, DT_CENTER);
    GdiFlush();
    const auto* src = static_cast<const uint32_t*>(bits);
    for (int py = 0; py < kClockHeight; ++py)
        for (int px = 0; px < kClockWidth; ++px) {
            const size_t i = static_cast<size_t>(py) * kClockWidth + px;
            out[i] = panel_rgba(src[i], card_alpha(px, py, kClockWidth, kClockHeight, kClockRadius));
        }
    SelectObject(dc, previous);
    DeleteObject(timeFont);
    DeleteObject(bitmap);
    DeleteDC(dc);
    return out;
}

std::vector<uint32_t> draw_notice_panel(const std::wstring& title, const std::vector<std::wstring>& lines) {
    std::vector<uint32_t> out(static_cast<size_t>(kOsdWidth) * kOsdHeight, 0);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = kOsdWidth;
    bi.bmiHeader.biHeight = -kOsdHeight;  // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bitmap = dc ? CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
    if (!bitmap || !bits) {
        if (dc)
            DeleteDC(dc);
        return out;
    }
    HGDIOBJ previous = SelectObject(dc, bitmap);
    const auto font = [](int height, int weight) {
        return CreateFontW(-height, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    };
    HFONT titleFont = font(44, FW_SEMIBOLD), bodyFont = font(28, FW_NORMAL);
    SetBkMode(dc, TRANSPARENT);
    fill(dc, 0, 0, kOsdWidth, kOsdHeight, kCard);
    // A yellow bar down the left edge, the title beside it, then each paragraph wrapped.
    rounded(dc, kMargin, 44, kMargin + 8, 100, 8, kYellow);
    text(dc, titleFont, title, kMargin + 28, 40, kOsdWidth - kMargin, 104, kYellow, DT_LEFT);
    int y = 132;
    SelectObject(dc, bodyFont);
    for (size_t i = 0; i < lines.size() && y < kOsdHeight - kMargin; ++i) {
        SetTextColor(dc, gdi(i == 0 ? kPrimary : kSecondary));
        RECT r{kMargin + 28, y, kOsdWidth - kMargin, kOsdHeight - kMargin};
        y += DrawTextW(dc, lines[i].c_str(), static_cast<int>(lines[i].size()), &r, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX) + 18;
    }
    GdiFlush();
    const auto* src = static_cast<const uint32_t*>(bits);
    for (int py = 0; py < kOsdHeight; ++py)
        for (int px = 0; px < kOsdWidth; ++px) {
            const size_t i = static_cast<size_t>(py) * kOsdWidth + px;
            out[i] = panel_rgba(src[i], card_alpha(px, py));
        }
    SelectObject(dc, previous);
    DeleteObject(titleFont);
    DeleteObject(bodyFont);
    DeleteObject(bitmap);
    DeleteDC(dc);
    return out;
}

std::vector<uint32_t> draw_regulator_panel(const OsdRegulatorCard& card) {
    constexpr int kW = kRegulatorCardWidth, kH = kOsdHeight, kPad = 28;
    std::vector<uint32_t> out(static_cast<size_t>(kW) * kH, 0);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = kW;
    bi.bmiHeader.biHeight = -kH;  // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bitmap = dc ? CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
    if (!bitmap || !bits) {
        if (dc)
            DeleteDC(dc);
        return out;
    }
    HGDIOBJ previous = SelectObject(dc, bitmap);
    const auto font = [](int height, int weight) {  // as the overlay card's
        return CreateFontW(-height, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    };
    HFONT labelFont = font(21, FW_NORMAL), valueFont = font(25, FW_SEMIBOLD), smallFont = font(18, FW_NORMAL);
    SetBkMode(dc, TRANSPARENT);
    fill(dc, 0, 0, kW, kH, kCard);
    text(dc, labelFont, lang::tr(L"Regulator"), kPad, 22, kW - kPad, 48, kSecondary, DT_LEFT);

    // Two upright gauges: the value now above, "target" its set value under it; full at the target (green), lower
    // while the regulator holds it down (yellow), greyed for an axis it leaves alone; the floor and the axis's name
    // under the gauge.
    const int gaugeTop = 124, gaugeBottom = 362, gaugeWidth = 44;
    const struct {
        const OsdGauge& g;
        const wchar_t* name;
        int centre;
    } gauges[] = {{card.focus, I18N(L"Focus"), kW * 3 / 10}, {card.periphery, I18N(L"Periphery"), kW * 7 / 10}};
    for (const auto& a : gauges) {
        const OsdGauge& g = a.g;
        const bool atTarget = g.current >= g.target - 0.5;
        const uint32_t colour = !g.regulated ? kSecondary : atTarget ? kGreen : kYellow;
        const int left = a.centre - 70, right = a.centre + 70;
        wchar_t number[32];
        swprintf_s(number, L"%.0f%%", g.current);
        text(dc, valueFont, number, left, 56, right, 88, colour, DT_CENTER);
        swprintf_s(number, L"%.0f%%", g.target);
        const std::wstring sub = g.regulated ? lang::trf(L"target {percent}", {{L"percent", number}})
                                             : std::wstring(lang::tr(L"not regulated"));
        text(dc, smallFont, sub, left, 88, right, 112, kSecondary, DT_CENTER);
        const int gl = a.centre - gaugeWidth / 2, gr = a.centre + gaugeWidth / 2;
        rounded(dc, gl, gaugeTop, gr, gaugeBottom, gaugeWidth, kTrack);
        const double span = g.target - g.floor;
        const double share = !g.regulated || span <= 0 ? 1.0 : std::clamp((g.current - g.floor) / span, 0.0, 1.0);
        const int fillHeight = static_cast<int>(std::lround((gaugeBottom - gaugeTop) * share));
        const int fillTop = gaugeBottom - std::max(gaugeWidth, fillHeight);
        rounded(dc, gl, fillTop, gr, gaugeBottom, gaugeWidth, !g.regulated ? mix(kTrack, kSecondary, 0.5) : colour);
        swprintf_s(number, L"%.0f%%", g.floor);
        text(dc, smallFont, g.regulated ? std::wstring(number) : std::wstring(), left, gaugeBottom + 4, right,
             gaugeBottom + 26, kSecondary, DT_CENTER);
        text(dc, labelFont, lang::tr(a.name), left, gaugeBottom + 26, right, gaugeBottom + 54, kPrimary, DT_CENTER);
    }
    if (!card.line.empty()) {  // on two lines where a language's is longer than the card
        SelectObject(dc, smallFont);
        SetTextColor(dc, gdi(card.lineTone == OsdTone::Warn   ? kYellow
                             : card.lineTone == OsdTone::Good ? kGreen
                                                              : kSecondary));
        RECT r{kPad / 2, gaugeBottom + 60, kW - kPad / 2, kH - 10};
        DrawTextW(dc, card.line.c_str(), static_cast<int>(card.line.size()), &r,
                  DT_CENTER | DT_WORDBREAK | DT_NOPREFIX | DT_END_ELLIPSIS);
    }
    GdiFlush();
    const auto* src = static_cast<const uint32_t*>(bits);
    for (int py = 0; py < kH; ++py)
        for (int px = 0; px < kW; ++px) {
            const size_t i = static_cast<size_t>(py) * kW + px;
            out[i] = panel_rgba(src[i], card_alpha(px, py, kW, kH));
        }
    SelectObject(dc, previous);
    for (HFONT f : {labelFont, valueFont, smallFont})
        DeleteObject(f);
    DeleteObject(bitmap);
    DeleteDC(dc);
    return out;
}

std::vector<uint32_t> osd_image(const std::vector<uint32_t>& card, const std::vector<uint32_t>& gauges) {
    if (card.size() != static_cast<size_t>(kOsdWidth) * kOsdHeight)
        return {};
    std::vector<uint32_t> out(static_cast<size_t>(kOsdImageWidth) * kOsdHeight, 0);  // clear (premultiplied black)
    const bool withGauges = gauges.size() == static_cast<size_t>(kRegulatorCardWidth) * kOsdHeight;
    for (int y = 0; y < kOsdHeight; ++y) {
        std::copy_n(card.begin() + static_cast<ptrdiff_t>(y) * kOsdWidth, kOsdWidth,
                    out.begin() + static_cast<ptrdiff_t>(y) * kOsdImageWidth);
        if (withGauges)
            std::copy_n(gauges.begin() + static_cast<ptrdiff_t>(y) * kRegulatorCardWidth, kRegulatorCardWidth,
                        out.begin() + static_cast<ptrdiff_t>(y) * kOsdImageWidth + kOsdWidth + kRegulatorCardGap);
    }
    return out;
}

}  // namespace simqvfr
