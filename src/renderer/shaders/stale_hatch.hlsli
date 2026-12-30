// The stale-lighting hatch (BAKE design 5.2): instances whose bake is out of date are drawn a second
// time over themselves with amber diagonal stripes, in screen space so the pattern reads the same at
// any distance. Unshaded, like the selection outline: it marks the object, it is not a surface.

static const float3 kStaleHatchColour = float3(1.0f, 0.62f, 0.10f);
static const uint   kStaleHatchPeriod = 12u;   // pixels between stripe starts
static const uint   kStaleHatchWidth = 4u;     // pixels of each stripe

// 1 on a stripe pixel, 0 between stripes.
float stale_hatch_coverage(float2 pixel) {
    const uint2 p = uint2(pixel);
    return (p.x + p.y) % kStaleHatchPeriod < kStaleHatchWidth ? 1.0f : 0.0f;
}

// Meshes the game does not draw at rest (the editor's Everything view): pink stripes on the other
// diagonal, so they never read as the stale hatch.
static const float3 kHiddenInGameColour = float3(1.0f, 0.2f, 0.8f);

float hidden_in_game_coverage(float2 pixel) {
    const uint2 p = uint2(pixel);
    return (p.x + kStaleHatchPeriod * 1024u - p.y) % kStaleHatchPeriod < kStaleHatchWidth ? 1.0f : 0.0f;
}
