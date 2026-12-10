#version 450
// Cada punto → un cuadrado de lado 0.5 (NDC) con el color del punto
layout(points) in;
layout(triangle_strip, max_vertices = 4) out;
layout(location = 0) in vec4 c[];
layout(location = 0) out vec4 o;
void main()
{
   for (int i = 0; i < 4; i++) {
      gl_Position = gl_in[0].gl_Position + vec4((i & 1) * 0.5 - 0.25, (i >> 1) * 0.5 - 0.25, 0.0, 0.0);
      o = c[0];
      EmitVertex();
   }
}
