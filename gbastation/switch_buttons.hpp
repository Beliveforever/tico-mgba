#pragma once
#include <cstdint>
// Switch buttons by their Nintendo names, as the Controls tab spells them.
enum class SwitchButton
{
    A, B, X, Y, L, R, ZL, ZR, Plus, Minus, StickL, StickR, Up, Down, Left, Right,
    LStickUp, LStickDown, LStickLeft, LStickRight, RStickUp, RStickDown, RStickLeft, RStickRight, Count
};

static constexpr uint32_t SwitchBit(SwitchButton button)
{
    return 1u << static_cast<unsigned>(button);
}
