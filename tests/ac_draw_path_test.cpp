// Assetto Corsa's mod 0.9.7, the draw path's last-lookup memo (src/games/ac/mod_draw_memo.h) beside ps_info and vs_info:
// the same shader again answers from it, another shader (a shader changed between draws) never does, and once its
// cache is cleared (the service made new shaders, a session's end: an address may hold a new object) it answers nothing
// until the cache answered again. The draw path's behaviour (the A/B switch, the forced refusal, a session restart) is
// the W1..W5 WARP tests', which run the same code unchanged.
#include "games/ac/mod_draw_memo.h"
#include "test_util.h"

using namespace acmod;

int SIM_QVFR_TEST_MAIN() {
    struct Info {
        int id = 0;
    };
    Info a{1}, b{2};
    int shaderA = 0, shaderB = 0;
    LastLookup<Info> m;
    check(!m.find(&shaderA) && !m.find(nullptr), "memo: empty answers nothing");
    m.remember(&shaderA, &a);
    check(m.find(&shaderA) == &a && !m.find(&shaderB) && !m.find(nullptr),
          "memo: the same shader again from it; another shader (changed between draws) never");
    m.remember(&shaderB, &b);
    check(m.find(&shaderB) == &b && !m.find(&shaderA), "memo: the last lookup only");
    m.forget();  // the cache cleared (new shaders made, a session's end)
    check(!m.find(&shaderB) && !m.find(&shaderA), "memo: forgotten with its cache: nothing until the cache answers again");
    return test_result();
}
