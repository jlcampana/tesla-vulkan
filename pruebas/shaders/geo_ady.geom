#version 450
// Triángulos con adyacencia: dibuja el de los vértices 0, 2, 4 con el color del vértice 1 (adyacente)
layout(triangles_adjacency) in;
layout(triangle_strip, max_vertices = 3) out;
layout(location = 0) in vec4 c[];
layout(location = 0) out vec4 o;
void main()
{
   for (int i = 0; i < 3; i++) {
      gl_Position = gl_in[2 * i].gl_Position;
      o = c[1];
      EmitVertex();
   }
}
