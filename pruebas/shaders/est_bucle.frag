#version 450
// Un bucle de verdad (con saltos): rojo = x / 64
layout(location = 0) in vec4 v_col;
layout(location = 0) out vec4 o0;
void main()
{
   float a = 0.0;
   for (int i = 0; i < int(gl_FragCoord.x); i++)
      a += 1.0 / 64.0;
   o0 = vec4(a, v_col.g, 0.0, 1.0);
}
