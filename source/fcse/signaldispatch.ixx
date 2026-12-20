module;

#include <common.hxx>

export module signaldispatch;

import dunia;

// The listener of the game's named input signals, found the way FCSE's own Dunia bindings find it
// (tools/FCSE/include/dunia/input.h): its first ten bytes, which other plugins' hooks rewrite, are
// left out, so the lookup works whichever plugin hooked it first. Found once, before any hook here.
export void* dunia_signal_dispatch()
{
    static auto* pDispatch = dunia_find(
        "53 55 56 57 8B F9 75 ? 83 C8 01 A3 ? ? ? ? C7 05 ? ? ? ? ? ? ? ? "
        "A8 02 75 ? 83 C8 02 A3 ? ? ? ? C7 05 ? ? ? ? 78 D9 03 A7", -10);
    return pDispatch;
}
