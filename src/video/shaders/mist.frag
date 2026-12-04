#version 450
#extension GL_GOOGLE_include_directive : require
// (macOS / Linux) The light in the game's fog (atmosphere.glsl mist_light) at
// each pixel of the world viewport, worked out once before the 3D pass: it
// depends on the direction of the pixel only, and r3d.frag (MIST_IMAGE) reads
// it from here instead of carrying the noise of mist_light itself, which made
// the whole 3D shader slower (R3DRenderer::record_mist)
#define ATMOSPHERE_BINDING 2
#include "atmosphere.glsl"

layout(push_constant) uniform Viewport {
    mat4 proj;      // the world viewport's lens, as r3d.vert gets it (x and y scale and offset used)
    vec4 sun;
    vec4 fog_color;
    vec4 params;    // the world viewport in target pixels: x, y, width, height (as drawn, with the jitter)
    vec4 quality;
} vp;

layout(location = 0) out float out_mist;

void main() {
    // The pixel's direction in view space, as the 3D pass's surfaces seen there
    // (view_pos, along the same line: mist_light normalizes it)
    vec2 ndc = (gl_FragCoord.xy - vp.params.xy) / vp.params.zw * 2.0 - 1.0;
    vec3 dir = vec3((ndc.x + vp.proj[2][0]) / vp.proj[0][0], (ndc.y + vp.proj[2][1]) / vp.proj[1][1], -1.0);
    out_mist = mist_light(dir).r;
}
