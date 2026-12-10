#version 450
// Cada punto sale como punto de 8 píxeles (gl_PointSize escrito en el GS)
layout(points) in;
layout(points, max_vertices = 1) out;
layout(location = 0) in vec4 c[];
layout(location = 0) out vec4 o;
void main()
{
   gl_Position = gl_in[0].gl_Position;
   gl_PointSize = 8.0;
   o = c[0];
   EmitVertex();
}
