#version 450

layout(location = 0) in vec3 aPos;
layout(location = 1) in vec3 aStq;
layout(location = 2) in vec4 aCol;
layout(location = 3) in float aFog;

layout(push_constant) uniform PC {
    vec3 uFogCol;
    float uZBias;
    vec4 uClampRegion;
    vec2 uTexSize;
    vec2 uUvScale;
    float uAref;
    float uFixAlpha;
    uint uFlags0;
    uint uFlags1;
} pc;

layout(location = 0) out vec3 vStq;
layout(location = 1) out vec4 vCol;
layout(location = 2) out float vFog;

void main()
{
    gl_Position = vec4(aPos.x, aPos.y, (pc.uZBias > 0.0) ? min(aPos.z + pc.uZBias, 0.999999) : aPos.z, 1.0);
    gl_PointSize = 1.0;
    vStq = aStq;
    vCol = aCol;
    vFog = aFog;
}
