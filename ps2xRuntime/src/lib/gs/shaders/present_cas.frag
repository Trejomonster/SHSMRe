#version 450

layout(location = 0) in vec2 vUv;

layout(set = 0, binding = 0) uniform sampler2D uFrameTex;

layout(push_constant) uniform PresentPC {
    vec4 uDstRectNdc;
    vec2 uUvMax;
    vec2 uTexelSize;
    float uSharpness;
    float uFxaaEnabled;
    float uGamma;
    float uContrast;
    float uSaturation;
    float uColorTemp;
    float uBloomBoost;
    float uShadowSoftness;
} pc;

layout(location = 0) out vec4 finalColor;

float luma(vec3 rgb)
{
    return dot(rgb, vec3(0.299, 0.587, 0.114));
}

vec3 sampleFxaa(vec2 uv)
{
    vec3 rgbM  = texture(uFrameTex, uv).rgb;
    vec3 rgbNW = texture(uFrameTex, uv + vec2(-pc.uTexelSize.x, -pc.uTexelSize.y)).rgb;
    vec3 rgbNE = texture(uFrameTex, uv + vec2( pc.uTexelSize.x, -pc.uTexelSize.y)).rgb;
    vec3 rgbSW = texture(uFrameTex, uv + vec2(-pc.uTexelSize.x,  pc.uTexelSize.y)).rgb;
    vec3 rgbSE = texture(uFrameTex, uv + vec2( pc.uTexelSize.x,  pc.uTexelSize.y)).rgb;

    float lumaM  = luma(rgbM);
    float lumaNW = luma(rgbNW);
    float lumaNE = luma(rgbNE);
    float lumaSW = luma(rgbSW);
    float lumaSE = luma(rgbSE);

    float lumaMin = min(lumaM, min(min(lumaNW, lumaNE), min(lumaSW, lumaSE)));
    float lumaMax = max(lumaM, max(max(lumaNW, lumaNE), max(lumaSW, lumaSE)));
    float lumaRange = lumaMax - lumaMin;

    if (lumaRange < max(0.0312, lumaMax * 0.125))
        return rgbM;

    vec2 dir;
    dir.x = -((lumaNW + lumaNE) - (lumaSW + lumaSE));
    dir.y =  ((lumaNW + lumaSW) - (lumaNE + lumaSE));

    float dirReduce = max((lumaNW + lumaNE + lumaSW + lumaSE) * 0.03125, 1.0 / 128.0);
    float rcpDirMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + dirReduce);
    dir = clamp(dir * rcpDirMin, vec2(-8.0), vec2(8.0)) * pc.uTexelSize;

    vec3 rgbA = 0.5 * (
        texture(uFrameTex, uv + dir * (1.0 / 3.0 - 0.5)).rgb +
        texture(uFrameTex, uv + dir * (2.0 / 3.0 - 0.5)).rgb);
    vec3 rgbB = rgbA * 0.5 + 0.25 * (
        texture(uFrameTex, uv + dir * -0.5).rgb +
        texture(uFrameTex, uv + dir *  0.5).rgb);

    float lumaB = luma(rgbB);
    return (lumaB < lumaMin || lumaB > lumaMax) ? rgbA : rgbB;
}

void main()
{
    vec3 c = (pc.uFxaaEnabled > 0.5) ? sampleFxaa(vUv) : texture(uFrameTex, vUv).rgb;
    vec3 outCol = c;

    if (pc.uSharpness > 0.001)
    {
        vec3 n = texture(uFrameTex, vUv + vec2(0.0, -pc.uTexelSize.y)).rgb;
        vec3 s = texture(uFrameTex, vUv + vec2(0.0,  pc.uTexelSize.y)).rgb;
        vec3 e = texture(uFrameTex, vUv + vec2( pc.uTexelSize.x, 0.0)).rgb;
        vec3 w = texture(uFrameTex, vUv + vec2(-pc.uTexelSize.x, 0.0)).rgb;
        vec3 mn = min(c, min(min(n, s), min(e, w)));
        vec3 mx = max(c, max(max(n, s), max(e, w)));
        vec3 amp = clamp(min(mn, 1.0 - mx) / max(mx, vec3(1e-4)), 0.0, 1.0);
        vec3 weight = -sqrt(amp) * (pc.uSharpness * 0.2);
        outCol = clamp((c + (n + s + e + w) * weight) / (1.0 + 4.0 * weight), 0.0, 1.0);
    }

    if (pc.uShadowSoftness > 0.5)
    {
        float lm = luma(outCol);
        if (lm < 0.36)
        {
            float rad = (pc.uShadowSoftness > 1.5) ? 2.25 : 1.35;
            vec2 off = pc.uTexelSize * rad;
            vec3 s0 = texture(uFrameTex, vUv + vec2(-off.x, -off.y)).rgb;
            vec3 s1 = texture(uFrameTex, vUv + vec2( off.x, -off.y)).rgb;
            vec3 s2 = texture(uFrameTex, vUv + vec2(-off.x,  off.y)).rgb;
            vec3 s3 = texture(uFrameTex, vUv + vec2( off.x,  off.y)).rgb;
            vec3 avg = (s0 + s1 + s2 + s3) * 0.25;
            float diff = abs(luma(avg) - lm);
            float w = clamp((0.36 - lm) / 0.36, 0.0, 1.0) * smoothstep(0.18, 0.02, diff);
            float str = (pc.uShadowSoftness > 1.5) ? 0.55 : 0.32;
            outCol = mix(outCol, avg, w * str);
        }
    }

    if (abs(pc.uBloomBoost) > 0.01)
    {
        if (pc.uBloomBoost > 0.0)
        {
            vec2 bOff = pc.uTexelSize * 3.5;
            vec3 b0 = max(texture(uFrameTex, vUv + vec2(-bOff.x, -bOff.y)).rgb - vec3(0.58), vec3(0.0));
            vec3 b1 = max(texture(uFrameTex, vUv + vec2( bOff.x, -bOff.y)).rgb - vec3(0.58), vec3(0.0));
            vec3 b2 = max(texture(uFrameTex, vUv + vec2(-bOff.x,  bOff.y)).rgb - vec3(0.58), vec3(0.0));
            vec3 b3 = max(texture(uFrameTex, vUv + vec2( bOff.x,  bOff.y)).rgb - vec3(0.58), vec3(0.0));
            vec3 bC = max(outCol - vec3(0.58), vec3(0.0));
            vec3 halo = (b0 + b1 + b2 + b3 + bC) * 0.2;
            outCol = clamp(outCol + halo * (pc.uBloomBoost * 0.55), 0.0, 1.0);
        }
        else
        {
            float lm = luma(outCol);
            float over = max(lm - 0.62, 0.0);
            outCol = clamp(outCol / (1.0 + over * (-pc.uBloomBoost * 0.85)), 0.0, 1.0);
        }
    }

    if (abs(pc.uGamma - 1.0) > 0.005)
    {
        outCol = pow(max(outCol, vec3(0.0)), vec3(1.0 / max(pc.uGamma, 0.25)));
    }

    if (abs(pc.uContrast - 1.0) > 0.005)
    {
        outCol = clamp((outCol - vec3(0.5)) * pc.uContrast + vec3(0.5), 0.0, 1.0);
    }

    if (abs(pc.uSaturation - 1.0) > 0.005)
    {
        float g = luma(outCol);
        outCol = clamp(mix(vec3(g), outCol, pc.uSaturation), 0.0, 1.0);
    }

    if (abs(pc.uColorTemp) > 0.005)
    {
        vec3 tint = vec3(1.0 + pc.uColorTemp * 0.14, 1.0 + pc.uColorTemp * 0.025, 1.0 - pc.uColorTemp * 0.14);
        outCol = clamp(outCol * tint, 0.0, 1.0);
    }

    finalColor = vec4(outCol, 1.0);
}
