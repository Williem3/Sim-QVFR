// Assetto Corsa's mod: what the gate's parts (mod_gate.cpp, mod_fence.cpp) share.
#pragma once

namespace acmod {

namespace gate_impl {

template <class T> void drop(T*& p) {
    if (p)
        p->Release();
    p = nullptr;
}

}  // namespace gate_impl

}  // namespace acmod
