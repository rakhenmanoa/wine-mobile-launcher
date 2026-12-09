#version 450
// 8 échantillons bilinéaires par pixel, texture 1024x1024 RGBA8
layout(set = 0, binding = 0) uniform sampler2D tex;
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 o;
void main() {
    vec2 b = uv * vec2(1.875, 1.0547);
    vec4 s = texture(tex, b);
    s += texture(tex, b + vec2( 0.37, 0.11) / 1024.0);
    s += texture(tex, b + vec2(-0.29, 0.43) / 1024.0);
    s += texture(tex, b + vec2( 0.61,-0.17) / 1024.0);
    s += texture(tex, b + vec2(-0.53,-0.41) / 1024.0);
    s += texture(tex, b + vec2( 0.13, 0.67) / 1024.0);
    s += texture(tex, b + vec2(-0.71, 0.05) / 1024.0);
    s += texture(tex, b + vec2( 0.89,-0.59) / 1024.0);
    o = s * 0.125;
}
