#pragma once
// How the Quest game's scripts turn a real number into a whole one: out of range it stops at the nearest limit, and
// not-a-number gives 0, where the PC gives 0x80000000. Written out, so that every PC build checks it (below).
// From lib01a705a692929f30.so: Floor 0x85f8 (fcvtzs x8), Sin 0x78bc and InvTan 0x82e8 (fcvtzu w8).

namespace quest_numbers {

constexpr long long kMost = 9223372036854775807ll, kLeast = -kMost - 1;

constexpr long long to_i64(float v) {
    if (v != v) return 0;
    if (v >= 9223372036854775808.0f) return kMost;
    if (v < -9223372036854775808.0f) return kLeast;
    return static_cast<long long>(v);
}

constexpr unsigned to_u32(float v) {
    if (!(v > 0.0f)) return 0u;
    return v >= 4294967296.0f ? 0xffffffffu : static_cast<unsigned>(v);
}

constexpr float floor(float v) {
    const long long whole = to_i64(v);
    return static_cast<float>(static_cast<float>(whole) > v ? whole - 1 : whole);
}

static_assert(floor(3.0e9f) == 3.0e9f, "30,000 rounded to 5 digits stays 30,000; the PC's 32 bits can't hold it");
static_assert(floor(2.75f) == 2.0f && floor(-2.25f) == -3.0f && floor(-2.0f) == -2.0f);
static_assert(to_i64(1.0e30f) == kMost && to_i64(-1.0e30f) == kLeast && to_i64(__builtin_nanf("")) == 0);
static_assert(to_u32(5.0e9f) == 0xffffffffu && to_u32(-1.0f) == 0u && to_u32(199.9f) == 199u && to_u32(__builtin_nanf("")) == 0u);

}  // namespace quest_numbers
