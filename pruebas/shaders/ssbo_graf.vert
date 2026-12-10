#version 450
// SSBO en el shader de vértices: las posiciones salen de un buffer (imagenes: ssbo_graficos)
layout(set = 0, binding = 0) readonly buffer P { vec4 pos[]; };
layout(location = 0) flat out uint n;
void main()
{
   gl_Position = pos[gl_VertexIndex];
   n = uint(pos.length());
}
