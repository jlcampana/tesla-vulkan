#version 450
#extension GL_EXT_terminate_invocation : require
// Las x impares acaban dentro de un bucle que sin terminar de verdad no saldría nunca
layout(location = 0) in vec4 v_col;
layout(location = 0) out vec4 o0;
layout(location = 1) out vec4 o1;
void main()
{
   while ((int(gl_FragCoord.x) & 1) == 1)
      terminateInvocation;
   o0 = vec4(1.0, 1.0, 0.0, 1.0);
   o1 = o0;
}
