#version 450
// Mezcla de doble fuente: el color y, en el índice 1, el factor (1, 0.5, 0)
layout(location = 0) in vec4 v_col;
layout(location = 0, index = 0) out vec4 o0;
layout(location = 0, index = 1) out vec4 o1;
void main()
{
   o0 = v_col;
   o1 = vec4(1.0, 0.5, 0.0, 1.0);
}
