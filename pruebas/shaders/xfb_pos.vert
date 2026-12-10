#version 450
// Captura gl_Position (paso 16)
layout(location = 0) in vec4 pos;
layout(xfb_buffer = 0, xfb_stride = 16) out gl_PerVertex {
   layout(xfb_offset = 0) vec4 gl_Position;
};
void main()
{
   gl_Position = vec4(pos.xyz, 1.0);
}
