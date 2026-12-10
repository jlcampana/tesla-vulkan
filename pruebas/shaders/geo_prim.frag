#version 450
// Color según gl_PrimitiveID (escrito por el GS)
layout(location = 0) out vec4 o;
void main()
{
   o = vec4(float(gl_PrimitiveID) * 0.25 + 0.25, 0.0, 0.0, 1.0);
}
