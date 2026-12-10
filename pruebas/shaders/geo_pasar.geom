#version 450
// Pasa el triángulo, con el color girado (bgra) para ver que el GS se ejecuta
layout(triangles) in;
layout(triangle_strip, max_vertices = 3) out;
layout(location = 0) in vec4 c[];
layout(location = 0) out vec4 o;
void main()
{
   for (int i = 0; i < 3; i++) {
      gl_Position = gl_in[i].gl_Position;
      o = c[i].bgra;
      EmitVertex();
   }
   EndPrimitive();
}
