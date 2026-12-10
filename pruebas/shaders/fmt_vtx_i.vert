#version 450
// Un atributo de vértice de cualquier formato, pasado tal cual (como float) al fragment shader
layout(location = 0) in ivec4 a;
layout(location = 0) flat out vec4 v;
void main()
{
   vec2 p = vec2((gl_VertexIndex & 1) * 4.0 - 1.0, (gl_VertexIndex >> 1) * 4.0 - 1.0);
   gl_Position = vec4(p, 0.0, 1.0);
   v = vec4(a);
}
