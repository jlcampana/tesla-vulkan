#version 450
#extension GL_EXT_multiview : require
// Multiview: el color depende de la vista (gl_ViewIndex)
layout(location = 0) in vec4 pos;
layout(location = 0) out vec4 c;
void main()
{
   gl_Position = vec4(pos.xyz, 1.0);
   c = vec4(pos.w, 0.4, float(gl_ViewIndex) * 0.25, 1.0);
}
