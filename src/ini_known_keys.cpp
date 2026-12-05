#include "ini_known_keys.h"

#include <algorithm>
#include <cstring>
#include <iterator>

namespace simqvfr {
namespace {

const char* const kWords[] = {
#include "ini_known_words.inc"
};

}  // namespace

bool ini_key_known(const char* key) {
    if (!key || !*key)
        return false;
    // the generated list is sorted byte by byte (CMake's list(SORT)), as strcmp orders
    return std::binary_search(std::begin(kWords), std::end(kWords), key,
                              [](const char* a, const char* b) { return std::strcmp(a, b) < 0; });
}

int ini_known_word_count() {
    return static_cast<int>(std::size(kWords));
}

}  // namespace simqvfr
