#version 450

layout(location = 0) in vec3 vStq;
layout(location = 1) in vec4 vCol;
layout(location = 2) in float vFog;

layout(set = 0, binding = 0) uniform sampler2D uTex;

layout(location = 0) out vec4 oColor;

void main()
{
    vec4 s = texture(uTex, vStq.xy);
    oColor = vec4(0.0, 0.0, 0.0, s.g);
}
