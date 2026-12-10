#version 450
// Color de las constantes de empuje
layout(push_constant) uniform P { vec4 color; };
layout(location = 0) out vec4 o;
void main()
{
   o = color;
}
