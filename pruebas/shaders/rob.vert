#version 450
// Atributo leído de un buffer más corto que el draw
layout(location = 0) in vec4 pos;
layout(location = 0) out vec4 c;
void main()
{
   gl_Position = vec4(pos.xy, 0.0, 1.0);
   c = vec4(pos.zw, 0.0, 1.0);
}
