#version 450
// Grille de petits triangles (~1 pixel), générée à partir de gl_VertexIndex
layout(push_constant) uniform PC { uvec4 p; } pc;   // p.x = taille de la grille
void main() {
    uint grid = pc.p.x;
    uint tri  = uint(gl_VertexIndex) / 3u;
    uint v    = uint(gl_VertexIndex) % 3u;
    uint cell = tri >> 1;
    uint h    = tri & 1u;
    uint cx = cell % grid;
    uint cy = cell / grid;
    vec2 o;
    if (h == 0u) o = (v == 0u) ? vec2(0.0, 0.0) : ((v == 1u) ? vec2(1.0, 0.0) : vec2(0.0, 1.0));
    else         o = (v == 0u) ? vec2(1.0, 0.0) : ((v == 1u) ? vec2(1.0, 1.0) : vec2(0.0, 1.0));
    vec2 pos = (vec2(float(cx), float(cy)) + o) / float(grid) * 2.0 - 1.0;
    gl_Position = vec4(pos, 0.0, 1.0);
}
