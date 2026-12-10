#version 450
// Como est.vert, con el color sin interpolar (del vértice provocador)
layout(location = 0) in vec3 pos;
layout(location = 1) in vec4 col;
layout(location = 0) flat out vec4 v_col;
void main()
{
   gl_Position = vec4(pos, 1.0);
   v_col = col;
}
