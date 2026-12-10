#version 450
// Array de 2 cubos: (cubo 0, +X), (cubo 1, +X) / (cubo 0, -Y), (cubo 1, -Z)
layout(binding = 1) uniform samplerCubeArray t;
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_color;
void main()
{
   ivec2 q = ivec2(gl_FragCoord.xy) / 32;
   int k = q.x + 2 * q.y;
   vec4 d = k == 0 ? vec4(1, 0.1, 0.2, 0) : k == 1 ? vec4(1, 0.1, 0.2, 1) :
            k == 2 ? vec4(0.1, -1, 0.2, 0) : vec4(0.1, 0.2, -1, 1);
   o_color = texture(t, d);
}
