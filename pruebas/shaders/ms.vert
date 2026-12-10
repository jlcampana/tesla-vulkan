#version 450
// Posición (x, y, z) del buffer de vértices
layout(location = 0) in vec4 pos;
void main()
{
   gl_Position = vec4(pos.xyz, 1.0);
}
