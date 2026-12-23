// settings_menu_test: the menu helpers every part uses (declared in common.h).
#include "common.h"

using namespace simqvfr;

namespace settings_menu_test_impl {

// `item`'s line on the current page (-1: not there).
int at(const SettingsMenu& m, MenuItem item) {
    const std::vector<MenuItem> items = menu_page_items(m);
    const auto it = std::find(items.begin(), items.end(), item);
    return it == items.end() ? -1 : static_cast<int>(it - items.begin());
}
bool has(const SettingsMenu& m, MenuItem item) { return at(m, item) >= 0; }
// Selects `item` on the current page; false when it isn't there.
bool pick(SettingsMenu& m, MenuItem item) {
    const int i = at(m, item);
    if (i < 0)
        return false;
    m.selected = i;
    return true;
}
// `item`'s line (an empty one when it isn't on the page).
MenuLine line_of(const SettingsMenu& m, MenuItem item) {
    const int i = at(m, item);
    return i < 0 ? MenuLine{} : menu_lines(m)[static_cast<size_t>(i)];
}
// Goes to `page`, the page switch selected; false when the menu has none.
bool go(SettingsMenu& m, MenuPage page) {
    const std::vector<MenuPage> pages = menu_pages(m);
    const auto it = std::find(pages.begin(), pages.end(), page);
    if (it == pages.end())
        return false;
    m.page = static_cast<int>(it - pages.begin());
    m.selected = 0;
    return true;
}
bool has_page(const SettingsMenu& m, MenuPage page) {
    const std::vector<MenuPage> pages = menu_pages(m);
    return std::find(pages.begin(), pages.end(), page) != pages.end();
}

}  // namespace settings_menu_test_impl
