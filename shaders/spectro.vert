#version 450
// The spectrogram overlay: a quad whose texture coordinates ride in the colour attribute
layout(location=0) in vec2 inPos;     // NDC
layout(location=1) in vec3 inColor;   // (u, v, unused)

layout(location=0) out vec2 vUV;

void main() {
    gl_Position = vec4(inPos, 0.0, 1.0);
    vUV = inColor.xy;
}
