#version 450
// Posición (x, y, z) y en w un valor que se pasa como color
layout(location = 0) in vec4 pos;
layout(location = 0) out vec4 c;
void main()
{
   gl_Position = vec4(pos.xyz, 1.0);
   c = vec4(pos.w, 0.4, 0.6, 1.0);
}
