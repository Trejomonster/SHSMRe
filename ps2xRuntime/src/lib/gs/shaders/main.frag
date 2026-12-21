#version 450

layout(location = 0) in vec3 vStq;
layout(location = 1) in vec4 vCol;
layout(location = 2) in float vFog;

layout(set = 0, binding = 0) uniform sampler2D uTex;
layout(set = 0, binding = 1) uniform sampler2D uDstTex;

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

layout(location = 0, index = 0) out vec4 oColor;
layout(location = 0, index = 1) out vec4 oBlend;

float wrapCoord(float c, float sz, int mode, float rMin, float rMax)
{
    if (mode == 0) return fract(c / sz) * sz;
    if (mode == 1) return clamp(c, 0.5, sz - 0.5);
    if (mode == 2) return clamp(c, rMin + 0.5, rMax + 0.5);
    int ci = int(floor(c));
    int mi = int(rMin);
    int xi = int(rMax);
    return float((ci & mi) | xi) + 0.5;
}

void main()
{
    int uDate      = int((pc.uFlags0 >> 0) & 1u);
    int uDatm      = int((pc.uFlags0 >> 1) & 1u);
    int uTme       = int((pc.uFlags0 >> 2) & 1u);
    int uTfx       = int((pc.uFlags0 >> 3) & 3u);
    int uTcc       = int((pc.uFlags0 >> 5) & 1u);
    int uFge       = int((pc.uFlags0 >> 6) & 1u);
    int uAte       = int((pc.uFlags0 >> 7) & 1u);
    int uAtst      = int((pc.uFlags0 >> 8) & 7u);
    int uAteInvert = int((pc.uFlags0 >> 11) & 1u);
    int uFba       = int((pc.uFlags0 >> 12) & 1u);
    int uWrapU     = int((pc.uFlags0 >> 13) & 3u);
    int uWrapV     = int((pc.uFlags0 >> 15) & 3u);
    int uBlendMode = int((pc.uFlags0 >> 17) & 7u);
    int uPabe      = int((pc.uFlags0 >> 20) & 1u);

    ivec4 uAlphaAbcd = ivec4(
        int((pc.uFlags1 >> 0) & 3u),
        int((pc.uFlags1 >> 2) & 3u),
        int((pc.uFlags1 >> 4) & 3u),
        int((pc.uFlags1 >> 6) & 3u)
    );

    if (uDate != 0)
    {
        float dstA = texelFetch(uDstTex, ivec2(gl_FragCoord.xy), 0).a;
        bool dstBit = (dstA >= 127.5 / 255.0);
        if ((uDatm == 0 && dstBit) || (uDatm != 0 && !dstBit))
            discard;
    }

    vec4 col = vCol;
    if (uTme != 0)
    {
        float qSafe = (abs(vStq.z) < 1e-6) ? ((vStq.z < 0.0) ? -1e-6 : 1e-6) : vStq.z;
        vec2 texelPos = (vStq.xy / qSafe) * pc.uTexSize;
        float u = wrapCoord(texelPos.x, pc.uTexSize.x, uWrapU, pc.uClampRegion.x, pc.uClampRegion.y);
        float v = wrapCoord(texelPos.y, pc.uTexSize.y, uWrapV, pc.uClampRegion.z, pc.uClampRegion.w);
        vec2 uv = (vec2(u, v) / pc.uTexSize) * pc.uUvScale;
        vec4 tex = texture(uTex, uv);

        vec3 vr = vCol.rgb * (255.0 / 128.0);
        float va = vCol.a * (255.0 / 128.0);
        if (uTfx == 0) // MODULATE
        {
            col.rgb = clamp(tex.rgb * vr, 0.0, 1.0);
            col.a = (uTcc != 0) ? clamp(tex.a * va, 0.0, 1.0) : vCol.a;
        }
        else if (uTfx == 1) // DECAL
        {
            col.rgb = tex.rgb;
            col.a = (uTcc != 0) ? tex.a : vCol.a;
        }
        else if (uTfx == 2) // HIGHLIGHT
        {
            col.rgb = clamp(tex.rgb * vr + vec3(vCol.a), 0.0, 1.0);
            col.a = (uTcc != 0) ? clamp(tex.a + vCol.a, 0.0, 1.0) : vCol.a;
        }
        else // HIGHLIGHT2
        {
            col.rgb = clamp(tex.rgb * vr + vec3(vCol.a), 0.0, 1.0);
            col.a = (uTcc != 0) ? tex.a : vCol.a;
        }
    }

    if (uFge != 0)
    {
        col.rgb = mix(pc.uFogCol, col.rgb, clamp(vFog, 0.0, 1.0));
    }

    if (uAte != 0)
    {
        float a255 = floor(col.a * 255.0 + 0.5);
        bool pass = true;
        if (uAtst == 0) pass = false;
        else if (uAtst == 1) pass = true;
        else if (uAtst == 2) pass = (a255 < pc.uAref);
        else if (uAtst == 3) pass = (a255 <= pc.uAref);
        else if (uAtst == 4) pass = (a255 == pc.uAref);
        else if (uAtst == 5) pass = (a255 >= pc.uAref);
        else if (uAtst == 6) pass = (a255 > pc.uAref);
        else if (uAtst == 7) pass = (a255 != pc.uAref);
        if (uAteInvert != 0) pass = !pass;
        if (!pass) discard;
    }

    float ps2AlphaFactor = clamp(col.a * (255.0 / 128.0), 0.0, 2.0);
    if (uPabe != 0 && col.a < (127.5 / 255.0))
    {
        ps2AlphaFactor = 1.0;
    }

    float outA = col.a;
    if (uFba != 0)
    {
        int ai = int(floor(outA * 255.0 + 0.5)) | 128;
        outA = float(ai) / 255.0;
    }
    uint alphaWrMask = (pc.uFlags1 >> 8) & 0xFFu;
    if (alphaWrMask != 0xFFu)
    {
        uint oldA = uint(floor(texelFetch(uDstTex, ivec2(gl_FragCoord.xy), 0).a * 255.0 + 0.5));
        uint newA = uint(floor(outA * 255.0 + 0.5));
        outA = float((oldA & ~alphaWrMask) | (newA & alphaWrMask)) / 255.0;
    }

    if (uBlendMode == 1) // 0x89: Cd * As / 128
    {
        oColor = vec4(vec3(clamp(ps2AlphaFactor, 0.0, 1.0)), outA);
        oBlend = vec4(1.0);
    }
    else if (uBlendMode == 2) // 0x69: Cd * (1 + FIX/128)
    {
        oColor = vec4(vec3(clamp(pc.uFixAlpha, 0.0, 1.0)), outA);
        oBlend = vec4(1.0);
    }
    else if (uBlendMode == 3) // additive with As or FIX > 1.0 (premultiply)
    {
        oColor = vec4(clamp(col.rgb * ps2AlphaFactor, 0.0, 1.0), outA);
        oBlend = vec4(1.0);
    }
    else if (uBlendMode == 4) // exact PS2 ALPHA_1 equation in shader
    {
        vec4 dst = texelFetch(uDstTex, ivec2(gl_FragCoord.xy), 0);
        if (uPabe != 0 && col.a < (127.5 / 255.0))
        {
            oColor = vec4(col.rgb, outA);
        }
        else
        {
            vec3 cA = (uAlphaAbcd.x == 0) ? col.rgb : ((uAlphaAbcd.x == 1) ? dst.rgb : vec3(0.0));
            vec3 cB = (uAlphaAbcd.y == 0) ? col.rgb : ((uAlphaAbcd.y == 1) ? dst.rgb : vec3(0.0));
            float cC = (uAlphaAbcd.z == 0) ? ps2AlphaFactor
                     : ((uAlphaAbcd.z == 1) ? clamp(dst.a * (255.0 / 128.0), 0.0, 2.0) : pc.uFixAlpha);
            vec3 cD = (uAlphaAbcd.w == 0) ? col.rgb : ((uAlphaAbcd.w == 1) ? dst.rgb : vec3(0.0));
            oColor = vec4(clamp((cA - cB) * cC + cD, 0.0, 1.0), outA);
        }
        oBlend = vec4(1.0);
    }
    else if (uBlendMode == 5) // 0x58 pass 1: clamp(Cs * 255/128, 0, 1) * Ad + Cd
    {
        oColor = vec4(clamp(col.rgb * (255.0 / 128.0), 0.0, 1.0), outA);
        oBlend = vec4(1.0);
    }
    else if (uBlendMode == 6) // 0x58 pass 2: clamp(Cs * 255/128 - 1, 0, 1) * Ad + Cd
    {
        oColor = vec4(clamp(col.rgb * (255.0 / 128.0) - vec3(1.0), 0.0, 1.0), outA);
        oBlend = vec4(1.0);
    }
    else
    {
        oColor = vec4(col.rgb, outA);
        oBlend = vec4(0.0, 0.0, 0.0, clamp(ps2AlphaFactor, 0.0, 1.0));
    }
}
