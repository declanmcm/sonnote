#version 450
layout(location = 0) in vec2 inPos;     // already in NDC (-1..1), converted on the CPU
layout(location = 1) in vec3 inColor;
layout(location = 2) in float inAlpha;
layout(location = 0) out vec4 fragColor;

void main() {
    gl_Position = vec4(inPos, 0.0, 1.0);
    fragColor = vec4(inColor, inAlpha);   // interpolated across the triangle
}
