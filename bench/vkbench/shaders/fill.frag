#version 450
// Fragment trivial : couleur constante
layout(push_constant) uniform PC { uvec4 p; } pc;
layout(location = 0) out vec4 o;
void main() {
    o = vec4(0.25);
}
