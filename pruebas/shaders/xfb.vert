#version 450
// Captura a = pos·2 (offset 0) y b = (índice, 7) (offset 16) en el buffer 0, paso 24
layout(location = 0) in vec4 pos;
layout(xfb_buffer = 0, xfb_offset = 0, xfb_stride = 24, location = 0) out vec4 a;
layout(xfb_buffer = 0, xfb_offset = 16, location = 1) out vec2 b;
void main()
{
   gl_Position = vec4(pos.xyz, 1.0);
   a = pos * 2.0;
   b = vec2(float(gl_VertexIndex), 7.0);
}
