const char* skinning_vert = R"(
#version 330 core
// This shader is our equivalent of Phantom Dust's SWBOS_vs.cso

layout (location = 0) in vec3 a_pos;
layout (location = 1) in vec2 a_texcoord;
layout (location = 2) in vec2 a_lightmap_uv;
layout (location = 3) in vec3 a_normal;
layout (location = 4) in vec2 a_blendindices;
layout (location = 5) in vec2 a_blendweights;

// DirectX 8 fixed-function pipeline uses SetTransform with a set of 255 transforms
uniform mat4 skin_xforms[256];
uniform int skin_palette[64];
uniform mat4 pvm;
uniform uint uv_divisor;
out vec2 texcoord;
out vec2 lightmap_uv;
out vec3 normal;

out vec2 weightsOut;
out ivec2 indicesOut;

int slotToPalette(int s) {
    // The data pulled from the vertex is an index into a buffer of joints,
    // represented as 3x4 matrices, and the buffer is effectively an array of vec4.
    // So, a joint is 3 elements large, which is why we divide by 3.

    // Elements 120 - 191 are joints in the original shader's buffer.
    if (s > 120) {
        // Get the index of the joint in a higher-level mat4 array.
        return (s - 120) / 3;
    }

    // The area mentioned above is enough for 24 joints. After that, additional
    // joints are stored at the start of the buffer. So we just divide by 3 and
    // adjust for element 0 being joint #25.
    return 24 + (s / 3);
}

void main() {
    // We map the large integer value into the [0, 1] range for texture lookups
    texcoord = a_texcoord / uv_divisor;
    lightmap_uv = a_lightmap_uv / uv_divisor;
    normal = a_normal / uv_divisor;

    // These are swapped because they were stored in a vector with BGRA ordering
    vec2 weights = a_blendweights.yx / 0xFF;

    // Convert to an index in the palette
    ivec2 paletteIdx = ivec2(0);
    paletteIdx.x = slotToPalette(int(a_blendindices.x));
    paletteIdx.y = slotToPalette(int(a_blendindices.y));

    // Look up the index in the palette.
    ivec2 indices = ivec2(0);
    indices.x = skin_palette[paletteIdx.x];
    indices.y = skin_palette[paletteIdx.y];

    // Blend between the joints.
    vec4 total_pos = vec4(0);
    for(int i = 0 ; i < 2 ; i++) {
        vec4 local_pos = skin_xforms[indices[i]] * vec4(a_pos, 1.0f);
        total_pos += (local_pos * weights[i]);
    }
    total_pos.w = 1.0;

    gl_Position = pvm * total_pos;
    weightsOut = weights;
    indicesOut = indices;
}
)";
