#version 450
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_color;

layout(set = 0, binding = 0) uniform sampler2D u_y;
layout(set = 0, binding = 1) uniform sampler2D u_cb;
layout(set = 0, binding = 2) uniform sampler2D u_cr;

layout(push_constant) uniform BlitParams {
    // 0 = SDR Full-range BT.709 (midpoint 128/255)
    // 1 = HDR10 Full-range BT.2020 PQ ST.2084 direct output (midpoint 0.5)
    // 2 = HDR10 Full-range BT.2020 PQ -> SDR BT.709 tone-mapped fallback
    uint mode;
    // 0 = Standard (sRGB / PQ)
    // 1 = Gamma 2.2 shadow correction
    uint gamma_mode;
} pc;

vec3 pq_to_linear_nits(vec3 pq) {
    const float m1 = 2610.0 / 16384.0;
    const float m2 = (2523.0 / 4096.0) * 128.0;
    const float c1 = 3424.0 / 4096.0;
    const float c2 = (2413.0 / 4096.0) * 32.0;
    const float c3 = (2392.0 / 4096.0) * 32.0;
    vec3 p = pow(max(pq, vec3(0.0)), vec3(1.0 / m2));
    vec3 num = max(p - c1, vec3(0.0));
    vec3 den = max(c2 - c3 * p, vec3(1e-6));
    return pow(num / den, vec3(1.0 / m1)) * 10000.0;
}

vec3 linear_nits_to_pq(vec3 nits) {
    const float m1 = 2610.0 / 16384.0;
    const float m2 = (2523.0 / 4096.0) * 128.0;
    const float c1 = 3424.0 / 4096.0;
    const float c2 = (2413.0 / 4096.0) * 32.0;
    const float c3 = (2392.0 / 4096.0) * 32.0;
    vec3 y = clamp(nits / 10000.0, 0.0, 1.0);
    vec3 ym1 = pow(y, vec3(m1));
    return pow((c1 + c2 * ym1) / (1.0 + c3 * ym1), vec3(m2));
}

vec3 srgb_to_linear(vec3 c) {
    c = clamp(c, 0.0, 1.0);
    vec3 lo = c / 12.92;
    vec3 hi = pow((c + 0.055) / 1.055, vec3(2.4));
    return mix(lo, hi, step(vec3(0.04045), c));
}

vec3 linear_to_srgb(vec3 c) {
    c = clamp(c, 0.0, 1.0);
    vec3 lo = c * 12.92;
    vec3 hi = 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055;
    return mix(lo, hi, step(vec3(0.0031308), c));
}

void main() {
    float y = texture(u_y, v_uv).r;
    if (pc.mode == 0u) {
        // Full-range BT.709 matrix, chroma midpoint 128/255 (exact match to PROTOCOL.md).
        float cb = texture(u_cb, v_uv).r - (128.0 / 255.0);
        float cr = texture(u_cr, v_uv).r - (128.0 / 255.0);
        float r = y + 1.5748 * cr;
        float g = y - 0.18732427 * cb - 0.46812427 * cr;
        float b = y + 1.8556 * cb;
        vec3 rgb = clamp(vec3(r, g, b), 0.0, 1.0);
        if (pc.gamma_mode == 1u) {
            vec3 lin = srgb_to_linear(rgb);
            rgb = pow(max(lin, vec3(0.0)), vec3(1.0 / 2.2));
        }
        o_color = vec4(rgb, 1.0);
    } else {
        // Full-range BT.2020 NCL matrix, chroma midpoint 0.5 (exact inverse of Granite VideoScaler).
        float cb = texture(u_cb, v_uv).r - 0.5;
        float cr = texture(u_cr, v_uv).r - 0.5;
        vec3 pq = clamp(vec3(
            y + 1.4746 * cr,
            y - 0.16455313 * cb - 0.57135313 * cr,
            y + 1.8814 * cb
        ), 0.0, 1.0);
        if (pc.mode == 1u) {
            if (pc.gamma_mode == 1u) {
                vec3 nits = pq_to_linear_nits(pq);
                vec3 sdr_norm = clamp(nits / 250.0, 0.0, 1.0);
                vec3 srgb_sig = linear_to_srgb(sdr_norm);
                vec3 corr_nits = pow(max(srgb_sig, vec3(0.0)), vec3(2.2)) * 250.0;
                float peak = max(nits.r, max(nits.g, nits.b));
                float blend = 1.0 - smoothstep(180.0, 250.0, peak);
                nits = mix(nits, corr_nits, blend);
                pq = linear_nits_to_pq(nits);
            }
            o_color = vec4(pq, 1.0);
        } else {
            // Fallback tone-map to SDR BT.709 (200 nits paper white) when device lacks HDR10 swapchain.
            vec3 lin2020 = pq_to_linear_nits(pq) / 200.0;
            vec3 lin709 = vec3(
                 1.660491 * lin2020.r - 0.587641 * lin2020.g - 0.072850 * lin2020.b,
                -0.124550 * lin2020.r + 1.132900 * lin2020.g - 0.008349 * lin2020.b,
                -0.018151 * lin2020.r - 0.100579 * lin2020.g + 1.118730 * lin2020.b
            );
            lin709 = max(lin709, vec3(0.0));
            vec3 mapped = lin709 / (1.0 + lin709);
            vec3 out_sdr = (pc.gamma_mode == 1u)
                ? pow(max(mapped, vec3(0.0)), vec3(1.0 / 2.2))
                : linear_to_srgb(mapped);
            o_color = vec4(out_sdr, 1.0);
        }
    }
}
