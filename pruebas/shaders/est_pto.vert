#version 450
// Puntos de 8 píxeles
layout(location = 0) in vec3 pos;
layout(location = 1) in vec4 col;
layout(location = 0) out vec4 v_col;
void main()
{
   gl_Position = vec4(pos, 1.0);
   gl_PointSize = 8.0;
   v_col = col;
}
