#version 450
// Divisor de atributos: cada instancia en un cuadrante, el color por instancia (binding 1, con divisor)
layout(location = 0) in vec4 pos;
layout(location = 1) in vec4 col;
layout(location = 0) out vec4 c;
void main()
{
   int q = gl_InstanceIndex;
   vec2 d = vec2(float(q & 1), float(q >> 1));
   gl_Position = vec4(pos.xy * 0.5 + d - 0.5, 0.0, 1.0);
   c = col;
}
