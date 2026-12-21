#version 450

layout(push_constant) uniform PresentPC {
    vec4 uDstRectNdc; // x0, y0, x1, y1
    vec2 uUvMax;
    vec2 uTexelSize;
    float uSharpness;
} pc;

layout(location = 0) out vec2 vUv;

void main()
{
    const vec2 kCorners[6] = vec2[6](
        vec2(0.0, 0.0),
        vec2(1.0, 0.0),
        vec2(1.0, 1.0),
        vec2(0.0, 0.0),
        vec2(1.0, 1.0),
        vec2(0.0, 1.0)
    );
    vec2 t = kCorners[gl_VertexIndex];
    vec2 pos = mix(pc.uDstRectNdc.xy, pc.uDstRectNdc.zw, t);
    gl_Position = vec4(pos, 0.0, 1.0);
    vUv = t * pc.uUvMax;
}
