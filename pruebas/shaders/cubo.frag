#version 450
// Cubo: cuadrantes +X, -Y / +Z, -Z
layout(binding = 1) uniform samplerCube t;
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_color;
void main()
{
   ivec2 q = ivec2(gl_FragCoord.xy) / 32;
   int k = q.x + 2 * q.y;
   vec3 d = k == 0 ? vec3(1, 0.1, 0.2) : k == 1 ? vec3(0.1, -1, 0.2) : k == 2 ? vec3(0.1, 0.2, 1) : vec3(0.1, 0.2, -1);
   o_color = texture(t, d);
}
