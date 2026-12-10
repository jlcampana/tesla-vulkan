#version 450
// Pasa el triángulo con el color de las constantes de empuje y la posición desplazada por un UBO
layout(triangles) in;
layout(triangle_strip, max_vertices = 3) out;
layout(push_constant) uniform P { vec4 color; };
layout(set = 0, binding = 0) uniform U { vec4 desp; };
layout(location = 0) out vec4 o;
void main()
{
   for (int i = 0; i < 3; i++) {
      gl_Position = gl_in[i].gl_Position + desp;
      o = color;
      EmitVertex();
   }
}
