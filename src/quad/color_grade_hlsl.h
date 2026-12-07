// Colour correction's HLSL, one source for every compositor that grades the picture: the core's compose shader
// (compose_shader.h: D3D12 and D3D11) and ATS/ETS2's corner (games/scssoftware/corner_present.cpp), so the focus area
// matches in every game. Each shader joins kColorGradeHlsl to its own pieces at compile time (hlsl_join, cas_hlsl.h).
//
// The shader joining it declares `grade` (float3 or float4) in its constants, filled by color_grade_constants
// (color_grade.h): x the exposure's scale (0: off), y the brightness's power, z the contrast's curve exponent in
// thousandths + 2048 x the saturation's scale in thousandths (a whole number, exact in a float).
#pragma once

namespace simqvfr {

inline constexpr char kColorGradeHlsl[] = R"(
// Colour correction of a linear colour (`grade`; off: as it was), in OpenXR Toolkit's manner but exposure first, as a
// camera's: the exposure scales the light; brightness is a power curve in display terms (gamma 2.2), so black stays
// black and white white (an offset would grey an OLED's blacks); contrast is an S-curve of the luminance about mid grey
// with its ends fixed, the colour following it (no hue shift, no clipping); then the saturation moves the colour from
// or towards its luminance (Rec. 709). The same for every view, so the focus area matches.
float3 color_grade(float3 c) {
    if (grade.x <= 0)
        return c;
    const float saturation1000 = floor(grade.z / 2048);
    const float contrast = (grade.z - saturation1000 * 2048) / 1000.0, saturation = saturation1000 / 1000.0;
    c = max(c, 0) * grade.x;
    float3 d = pow(pow(c, 1 / 2.2), grade.y);
    const float l = saturate(dot(d, float3(0.2126, 0.7152, 0.0722)));
    const float k = l < 0.5 ? 0.5 * pow(2 * l, contrast) : 1 - 0.5 * pow(2 - 2 * l, contrast);
    c = pow(max(d + (k - l), 0), 2.2);
    const float luma = dot(c, float3(0.2126, 0.7152, 0.0722));
    return max(lerp(luma.xxx, c, saturation), 0);
}
)";

}  // namespace simqvfr
