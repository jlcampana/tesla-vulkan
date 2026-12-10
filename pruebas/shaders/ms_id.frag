#version 450
// Por muestra: rojo = (id + 0.5) / 4, verde y azul = posición de la muestra
layout(location = 0) out vec4 o;
void main()
{
   o = vec4((float(gl_SampleID) + 0.5) / 4.0, gl_SamplePosition, 1.0);
}
