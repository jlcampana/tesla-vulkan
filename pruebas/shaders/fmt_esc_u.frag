#version 450
// Escribe el valor de las constantes de empuje
layout(push_constant) uniform PC { uvec4 v; } pc;
layout(location = 0) out uvec4 o;
void main()
{
   o = pc.v;
}
