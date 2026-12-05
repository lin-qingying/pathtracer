#version 330
#extension GL_ARB_separate_shader_objects : require

// Terrain vertex shader for the greedy-merged world mesh.
//
// Why this exists: the vanilla terrain shader samples UV 0..1 inside one block.
// A merged quad covers many blocks and repeats one sprite across all of them,
// which the vanilla vertex format cannot express. So the mesh carries, per
// vertex, a tile-space UV plus the sprite's atlas rect, and this shader does the
// remap. Everything else (lightmap, fog, projection) stays vanilla.

#include <minecraft:fog.glsl>
#include <minecraft:globals.glsl>
#include <minecraft:projection.glsl>
#include <minecraft:sample_lightmap.glsl>
#include <minecraft:terrainglobals.glsl>

// 36-byte vertex, see mcptracer::world::TerrainVertex:
//   Position : world-space float3
//   UV0      : tile-space UV, 0..tiles (fract() gives the position in a block)
//   UV1      : sprite atlas rect (u0, v0, u1, v1) as unorm16
//   Color    : flat albedo; only alpha is used here (see below)
//   UV2      : block / sky light, same units as vanilla (0..240)
layout(location = 0) in vec3 Position;
layout(location = 1) in vec2 UV0;
layout(location = 2) in vec4 UV1;
layout(location = 3) in vec4 Color;
layout(location = 4) in ivec2 UV2;

uniform sampler2D Sampler2;

layout(location = 0) out float sphericalVertexDistance;
layout(location = 1) out float cylindricalVertexDistance;
layout(location = 2) out vec4 vertexColor;
layout(location = 3) out vec2 tileUv;
layout(location = 4) out vec2 atlasOrigin;
layout(location = 5) out vec2 atlasSize;
layout(location = 6) out vec3 cameraRelativePos;

void main() {
    // CameraBlockPos is an integer block position, so subtracting it in fp32
    // stays exact far from the origin; this is the same trick vanilla uses.
    vec3 pos = Position - vec3(CameraBlockPos) + CameraOffset;
    gl_Position = ProjMat * ModelViewMat * vec4(pos, 1.0);

    sphericalVertexDistance = fog_spherical_distance(pos);
    cylindricalVertexDistance = fog_cylindrical_distance(pos);

    // Color.rgb currently carries the block's map colour (the path tracer's
    // albedo), not vanilla's per-face tint + ambient occlusion, so multiplying
    // it in here would double-tint every block. Only alpha is meaningful.
    vertexColor = sample_lightmap(Sampler2, UV2) * Color.a;

    tileUv = UV0;
    atlasOrigin = UV1.xy;
    atlasSize = UV1.zw - UV1.xy;
    cameraRelativePos = pos;
}
