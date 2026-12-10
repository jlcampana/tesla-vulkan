#version 450
// a al buffer 0 (paso 16) y b al buffer 1 (paso 8)
layout(location = 0) in vec4 pos;
layout(xfb_buffer = 0, xfb_offset = 0, xfb_stride = 16, location = 0) out vec4 a;
layout(xfb_buffer = 1, xfb_offset = 0, xfb_stride = 8, location = 1) out vec2 b;
void main()
{
   gl_Position = vec4(pos.xyz, 1.0);
   a = pos * 2.0;
   b = vec2(float(gl_VertexIndex), 7.0);
}
