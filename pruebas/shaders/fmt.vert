#version 450
// Un triángulo que cubre toda la imagen
void main()
{
   vec2 p = vec2((gl_VertexIndex & 1) * 4.0 - 1.0, (gl_VertexIndex >> 1) * 4.0 - 1.0);
   gl_Position = vec4(p, 0.0, 1.0);
}
