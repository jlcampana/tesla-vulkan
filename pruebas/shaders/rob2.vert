#version 450
// nullDescriptor: el atributo 1 viene de un buffer de vértices nulo
layout(location = 0) in vec4 pos;
layout(location = 1) in vec4 col;
layout(location = 0) out vec4 c;
void main()
{
   gl_Position = vec4(pos.xy, 0.0, 1.0);
   c = vec4(0.25, 0.5, 0.75, 1.0) + col;
}
