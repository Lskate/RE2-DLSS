// Contrast-adaptive sharpening of the DLSS output, after AMD FidelityFX CAS (MIT license) in its
// "better diagonals" form: every pixel is sharpened against its 4 direct neighbours, by less where
// its 3x3 neighbourhood already spans much of the signal range, so edges get no halos and soft
// detail gets the most. Reads what DLSS (and anything hooked into its evaluate) wrote, writes the
// texture TemporalUpscaler copies back into the game.
//
// Only the luminance is sharpened and the colour is scaled by its change: sharpening every channel
// on its own amplified the faint colour noise of dark scenes into coloured specks (red on RE2's green
// carpets), about 6 times more of them at 50-100%.

Texture2D<float4> g_input : register(t0);
RWTexture2D<float4> g_output : register(u0);

cbuffer Constants : register(b0) {
    float g_weight; // weight of each of the 4 neighbours at full sharpening: 0 (off) to -0.2
    uint g_width;
    uint g_height;
    uint g_space;   // SharpenSpace in PDPerfPlugin.cpp
};

static const uint kSpaceLinear = 1; // linear light (float textures): sharpened in gamma 2 space
static const float3 kLuma = float3(0.2126, 0.7152, 0.0722);

// Perceptual luminance: gamma 2 of linear luminance, or the luma of already encoded values
float load_luma(int2 p) {
    p = clamp(p, int2(0, 0), int2(int(g_width) - 1, int(g_height) - 1));
    const float y = dot(max(g_input.Load(int3(p, 0)).rgb, 0.0), kLuma);
    return g_space == kSpaceLinear ? sqrt(y) : y;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= g_width || id.y >= g_height) {
        return;
    }

    const int2 p = int2(id.xy);

    // a b c
    // d e f
    // g h i
    const float a = load_luma(p + int2(-1, -1));
    const float b = load_luma(p + int2(0, -1));
    const float c = load_luma(p + int2(1, -1));
    const float d = load_luma(p + int2(-1, 0));
    const float e = load_luma(p);
    const float f = load_luma(p + int2(1, 0));
    const float g = load_luma(p + int2(-1, 1));
    const float h = load_luma(p + int2(0, 1));
    const float i = load_luma(p + int2(1, 1));

    // Soft minimum and maximum: those of the cross plus those of the whole 3x3 (twice the range)
    float mn = min(min(min(d, e), min(f, b)), h);
    float mx = max(max(max(d, e), max(f, b)), h);
    mn += min(mn, min(min(a, c), min(g, i)));
    mx += max(mx, max(max(a, c), max(g, i)));

    // How far the neighbourhood stays from black and from white, relative to its brightness
    const float amount = sqrt(saturate(min(mn, 2.0 - mx) / max(mx, 1.0e-5)));

    const float w = amount * g_weight;
    const float sharpened = max(((b + d + f + h) * w + e) / (1.0 + 4.0 * w), 0.0);

    // The pixel's colour, scaled by how much its luminance changed (black stays black)
    float scale = e > 1.0e-6 ? sharpened / e : 1.0;

    if (g_space == kSpaceLinear) {
        scale *= scale;
    }

    const float4 center = g_input.Load(int3(p, 0));
    float3 rgb = max(center.rgb, 0.0) * scale;

    if (g_space != kSpaceLinear) {
        rgb = saturate(rgb);
    }

    g_output[id.xy] = float4(rgb, center.a);
}
