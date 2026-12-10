#version 450
// gl_PointCoord en rojo y verde; el color del vértice en azul
layout(location = 0) in vec4 v_col;
layout(location = 0) out vec4 o0;
void main()
{
   o0 = vec4(gl_PointCoord, v_col.b, 1.0);
}
