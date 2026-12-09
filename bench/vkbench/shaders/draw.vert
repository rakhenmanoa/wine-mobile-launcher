#version 450
// Un tout petit triangle par appel de dessin, position tirée de la constante poussée
layout(push_constant) uniform PC { uvec4 p; } pc;
void main() {
    uint v = uint(gl_VertexIndex) % 3u;
    vec2 base = vec2(float(pc.p.x & 255u), float((pc.p.x >> 8) & 255u)) / 256.0 * 2.0 - 1.0;
    vec2 o = (v == 0u) ? vec2(0.0, 0.0) : ((v == 1u) ? vec2(1.0, 0.0) : vec2(0.0, 1.0));
    gl_Position = vec4(base + o * 0.004, 0.0, 1.0);
}
