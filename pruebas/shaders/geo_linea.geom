#version 450
// Cada punto → una línea horizontal de lado a lado a su altura
layout(points) in;
layout(line_strip, max_vertices = 2) out;
layout(location = 0) in vec4 c[];
layout(location = 0) out vec4 o;
void main()
{
   gl_Position = vec4(-1.0, gl_in[0].gl_Position.y, 0.0, 1.0);
   o = c[0];
   EmitVertex();
   gl_Position = vec4(1.0, gl_in[0].gl_Position.y, 0.0, 1.0);
   o = c[0];
   EmitVertex();
}
