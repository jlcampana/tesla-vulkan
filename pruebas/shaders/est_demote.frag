#version 450
#extension GL_EXT_demote_to_helper_invocation : require
// Las x impares pasan a ayudantes: siguen para las derivadas y helperInvocationEXT() lo dice
layout(location = 0) in vec4 v_col;
layout(location = 0) out vec4 o0;
layout(location = 1) out vec4 o1;
void main()
{
   if ((int(gl_FragCoord.x) & 1) == 1)
      demote;
   float h = helperInvocationEXT() ? 1.0 : 0.0;
   o0 = vec4(abs(dFdx(h)), abs(dFdx(gl_FragCoord.x)), h, 1.0);
   o1 = o0;
}
