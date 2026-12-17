// Offline check of separate eyes (quad/eye_join.h, mod_api.h SqvfrFocusImages::separate_eyes): which of a game's
// swapchains are its eyes, when two eyes join, each eye's half of the joined image, the frame's release order, and the
// ABI entry read only where a mod's table reaches it.
#include <cstddef>

#include "mod_api/mod.hpp"
#include "quad/eye_join.h"
#include "test_util.h"

using namespace simqvfr;

namespace {

class SeparateEyes final : public sqvfr::FocusImages {
  public:
    bool separate_eyes() override { return true; }
};

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    // F1 25 through OpenComposite: two 5190 x 4168 eye chains at the size offered, and a 4 x 4 chain beside them.
    check(eye_chain_fit(5190, 4168, 1, 1, 5190, 4168, true) == EyeChainFit::Eye, "fit: an eye at the offered size");
    check(eye_chain_fit(3892, 3126, 1, 1, 5190, 4168, true) == EyeChainFit::Eye,
          "fit: an eye scaled by the game's own resolution setting (same shape)");
    check(eye_chain_fit(4, 4, 1, 1, 5190, 4168, true) == EyeChainFit::NotEye,
          "fit: OpenComposite's 4x4 chain is no eye");
    check(eye_chain_fit(10380, 4168, 1, 1, 5190, 4168, true) == EyeChainFit::NotEye,
          "fit: a double-wide chain is no separate eye (the double-wide path takes it)");
    check(eye_chain_fit(5190, 4168, 1, 1, 5190, 4168, false) == EyeChainFit::NotEye, "fit: a depth chain is no eye");
    check(eye_chain_fit(5190, 4168, 2, 1, 5190, 4168, true) == EyeChainFit::Refused, "fit: a texture array is refused");
    check(eye_chain_fit(5190, 4168, 1, 4, 5190, 4168, true) == EyeChainFit::Refused, "fit: MSAA is refused");
    check(eye_chain_fit(5190, 4168, 1, 1, 0, 0, true) == EyeChainFit::NotEye, "fit: no offered size, nothing taken");

    check(eye_chains_match(5190, 4168, 28, 5190, 4168, 28), "match: two eyes alike join");
    check(!eye_chains_match(5190, 4168, 28, 5190, 4160, 28), "match: sizes differ, no join");
    check(!eye_chains_match(5190, 4168, 28, 5190, 4168, 29), "match: formats differ, no join");
    check(!eye_chains_match(0, 0, 28, 0, 0, 28), "match: empty chains never join");

    const JoinRect whole{0, 0, 5190, 4168};
    const JoinRect left = joined_rect(0, whole, 5190), right = joined_rect(1, whole, 5190);
    check(left.x == 0 && left.width == 5190 && left.height == 4168, "rect: the left eye is the left half");
    check(right.x == 5190 && right.y == 0 && right.width == 5190, "rect: the right eye starts at the left's width");
    const JoinRect part = joined_rect(1, {16, 8, 5000, 4000}, 5190);
    check(part.x == 5206 && part.y == 8 && part.width == 5000 && part.height == 4000,
          "rect: a rect inside the eye keeps its place in that eye's half");

    EyePair pair;
    pair.chain[0] = 0x10;
    pair.chain[1] = 0x20;
    check(pair.eye_of(0x10) == 0 && pair.eye_of(0x20) == 1 && pair.eye_of(0x30) == -1 && pair.eye_of(0) == -1,
          "pair: each chain's eye, others none");
    bool swapped = true;
    check(pair.match_views(0x10, 0x20, swapped) && !swapped, "pair: views in creation order");
    check(pair.match_views(0x20, 0x10, swapped) && swapped && pair.chain[0] == 0x20 && pair.chain[1] == 0x10,
          "pair: views the other way round swap the eyes");
    check(!pair.match_views(0x10, 0x30, swapped), "pair: a frame with another chain is not joined");
    EyePair half;
    half.chain[0] = 0x10;
    check(!half.match_views(0x10, 0x20, swapped), "pair: one eye alone never matches");

    EyeReleases r;
    check(r.on_release(0) == EyeRelease::Hold && r.held == 0, "release: the first eye is held");
    check(r.on_release(1) == EyeRelease::Join && r.held == -1, "release: the second joins both");
    check(r.on_release(1) == EyeRelease::Hold, "release: either eye may come first");
    check(r.on_release(1) == EyeRelease::ReleaseHeld && r.held == 1,
          "release: the same eye again gives the held one back, the new one held");
    check(r.on_release(0) == EyeRelease::Join, "release: then the other joins");

    // The ABI: the entry is the table's last; a mod built before it has a table that stops short and is never asked.
    check(offsetof(SqvfrFocusImages, separate_eyes) == offsetof(SqvfrFocusImages, take_off_notice) + sizeof(void*),
          "abi: separate_eyes appended right after take_off_notice");
    check(offsetof(SqvfrFocusImages, separate_eyes) + sizeof(void*) == sizeof(SqvfrFocusImages),
          "abi: separate_eyes is the table's last entry");
    SeparateEyes images;
    const SqvfrFocusImages table = sqvfr::focus_images_table(images);
    check(table.separate_eyes && table.separate_eyes(table.self) == 1,
          "abi: the SDK's table answers the mod's override");
    sqvfr::FocusImages plain;
    const SqvfrFocusImages plainTable = sqvfr::focus_images_table(plain);
    check(plainTable.separate_eyes(plainTable.self) == 0, "abi: a mod that doesn't override answers double-wide");
    return test_result();
}
