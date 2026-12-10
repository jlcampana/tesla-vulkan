#version 450
// Cada punto → 3 vértices capturados: g = (x, y, i, color del VS)
layout(points) in;
layout(triangle_strip, max_vertices = 3) out;
layout(location = 0) in vec4 c[];
layout(xfb_buffer = 0, xfb_offset = 0, xfb_stride = 16, location = 0) out vec4 g;
void main()
{
   for (int i = 0; i < 3; i++) {
      gl_Position = gl_in[0].gl_Position;
      g = vec4(gl_in[0].gl_Position.xy, float(i), c[0].x);
      EmitVertex();
   }
}
