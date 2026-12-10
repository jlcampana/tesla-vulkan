#version 450
// Recorta lo que tenga x < 0; elimina los triángulos con alfa 0 en todos sus vértices
layout(location = 0) in vec3 pos;
layout(location = 1) in vec4 col;
layout(location = 0) out vec4 v_col;
out float gl_ClipDistance[1];
out float gl_CullDistance[1];
void main()
{
   gl_Position = vec4(pos, 1.0);
   gl_ClipDistance[0] = pos.x;
   gl_CullDistance[0] = col.a - 0.5;
   v_col = col;
}
