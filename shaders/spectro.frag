#version 450
layout(location=0) in vec2 vUV;
layout(location=0) out vec4 outColor;

layout(set=0, binding=0) uniform sampler2D uTex;

layout(push_constant) uniform PC {
    vec4 params;   // x: opacity
} pc;

// Dark purple -> red -> orange -> pale yellow, by level (0..1)
vec3 heat(float t) {
    const vec3 c0 = vec3(0.05, 0.02, 0.20);
    const vec3 c1 = vec3(0.55, 0.08, 0.50);
    const vec3 c2 = vec3(0.95, 0.30, 0.20);
    const vec3 c3 = vec3(1.00, 0.70, 0.15);
    const vec3 c4 = vec3(1.00, 1.00, 0.75);
    t = clamp(t, 0.0, 1.0) * 4.0;
    if (t < 1.0) return mix(c0, c1, t);
    if (t < 2.0) return mix(c1, c2, t - 1.0);
    if (t < 3.0) return mix(c2, c3, t - 2.0);
    return mix(c3, c4, t - 3.0);
}

void main() {
    float g = texture(uTex, vUV).r;
    // The quiet part fades out so the grid shows through
    float a = smoothstep(0.15, 0.6, g) * pc.params.x;
    outColor = vec4(heat(g), a);
}
