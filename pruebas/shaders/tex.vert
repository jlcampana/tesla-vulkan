#version 450
// Como vkcube: posiciones y coordenadas desde un UBO con gl_VertexIndex (sin buffers de vértices)
layout(std140, binding = 0) uniform U { vec4 pos[6]; vec4 uv[6]; } u;
layout(location = 0) out vec2 v_uv;
void main()
{
   gl_Position = u.pos[gl_VertexIndex];
   v_uv = u.uv[gl_VertexIndex].xy;
}
