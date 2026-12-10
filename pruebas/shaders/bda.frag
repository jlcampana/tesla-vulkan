#version 450
#extension GL_EXT_buffer_reference : require
// bufferDeviceAddress en un fragment shader: el color (y el alfa, en otra palabra) se leen por un puntero
layout(buffer_reference, std430) readonly buffer Col { vec4 c; uint pad; uint a; };
layout(push_constant) uniform P { Col col; };
layout(location = 0) in vec4 v_c;
layout(location = 0) out vec4 o;
void main()
{
   o = vec4(col.c.rgb, float(col.a) / 255.0);
}
