#version 330
#extension GL_ARB_separate_shader_objects : require

// Terrain fragment shader for the greedy-merged world mesh.
//
// Two things the vanilla terrain shader cannot do for us:
//  1. sample a sprite that repeats across a merged quad (fract() on the
//     tile-space UV, remapped into the sprite's atlas rect);
//  2. survive that repeated sampling with sensible mip selection: dFdx of the
//     *wrapped* UV is huge on the one-pixel seam between tiles, which snaps the
//     mip level to the smallest level and blurs the seam. Derivatives are taken
//     on the unwrapped varying instead and passed to textureGrad.

#include <minecraft:fog.glsl>
#include <minecraft:globals.glsl>
#include <minecraft:texture_sampling.glsl>
#include <minecraft:terrainglobals.glsl>

uniform sampler2D Sampler0;

layout(location = 0) in float sphericalVertexDistance;
layout(location = 1) in float cylindricalVertexDistance;
layout(location = 2) in vec4 vertexColor;
layout(location = 3) in vec2 tileUv;
layout(location = 4) in vec2 atlasOrigin;
layout(location = 5) in vec2 atlasSize;
layout(location = 6) in vec3 cameraRelativePos;

layout(location = 0) out vec4 fragColor;

// Vanilla bakes a per-face shade while building chunk meshes (top 1.0,
// bottom 0.5, +/-Z 0.8, +/-X 0.6). The mesher emits no normal and no room was
// spent on a face id, so the shade is recovered per pixel from the quad's
// screen-space derivatives. Every quad here is axis aligned, so this is exact
// up to the sign of the cross product, which is resolved against the view
// vector (back faces are culled, so the outward normal always faces us).
float faceShade(vec3 n) {
    vec3 a = abs(n);
    if (a.y > a.x && a.y > a.z) {
        return n.y >= 0.0 ? 1.0 : 0.5;
    }
    return a.x > a.z ? 0.6 : 0.8;
}

void main() {
    // Tile-space UV -> position inside the sprite -> atlas UV.
    vec2 inside = fract(tileUv);
    vec2 uv = atlasOrigin + inside * atlasSize;

    // Derivatives of the unwrapped coordinate: continuous across tile seams.
    vec2 du = dFdx(tileUv) * atlasSize;
    vec2 dv = dFdy(tileUv) * atlasSize;

    vec3 n = normalize(cross(dFdx(cameraRelativePos), dFdy(cameraRelativePos)));
    if (dot(n, cameraRelativePos) > 0.0) {
        n = -n;
    }

    vec4 texel = sampleNearest(Sampler0, uv, 1.0 / vec2(TextureSize),
                               du, dv, sqrt(du * du + dv * dv));
    // Translucent blocks are not in this mesh (they are left to the vanilla
    // pass), so a hard alpha test here is exactly the vanilla cutout rule and
    // gives leaves and plants their holes instead of solid quads.
    if (texel.a < 0.5) {
        discard;
    }
    vec4 color = texel * vertexColor * faceShade(n);

    fragColor = apply_fog(color, sphericalVertexDistance, cylindricalVertexDistance,
                          FogEnvironmentalStart, FogEnvironmentalEnd,
                          FogRenderDistanceStart, FogRenderDistanceEnd, FogColor);
}
