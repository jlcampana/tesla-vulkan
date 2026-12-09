#version 450
// Triángulo: posición y color por vértice, z por constantes de empuje
layout(location = 0) in vec2 pos;
layout(location = 1) in vec3 color;
layout(location = 0) out vec3 v_color;
layout(push_constant) uniform PC { float z; } pc;
void main()
{
   gl_Position = vec4(pos, pc.z, 1.0);
   v_color = color;
}
