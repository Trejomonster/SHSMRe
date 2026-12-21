#version 450

layout(location = 0) in vec3 vStq;
layout(location = 1) in vec4 vCol;
layout(location = 2) in float vFog;

layout(set = 0, binding = 0) uniform sampler2D uTex;
layout(set = 0, binding = 1) uniform sampler2D uClut;

layout(push_constant) uniform PC {
    vec3 uFogCol;
    float uZBias;
    vec4 uClampRegion;
    vec2 uTexSize;
    vec2 uUvScale;
    float uAref;
    float uFixAlpha;
    uint uFlags0; // low 3 bits = mode
    uint uFlags1;
} pc;

layout(location = 0) out vec4 oColor;

void main()
{
    int uMode = int(pc.uFlags0 & 7u);
    vec4 s = texture(uTex, vStq.xy);
    float a255 = floor(s.a * 255.0 + 0.5);
    if (uMode == 0)
        oColor = texture(uClut, vec2((a255 + 0.5) / 256.0, 0.5));
    else if (uMode == 1)
        oColor = texture(uClut, vec2((floor(a255 / 16.0) + 0.5) / 256.0, 0.5));
    else if (uMode == 2)
        oColor = texture(uClut, vec2((mod(a255, 16.0) + 0.5) / 256.0, 0.5));
    else
        oColor = vec4(s.a, s.a, s.a, s.a);
}
