#version 450
// 1D de 4 texels: cada cuadrante lee uno
layout(binding = 1) uniform sampler1D t;
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_color;
void main()
{
   ivec2 q = ivec2(gl_FragCoord.xy) / 32;
   o_color = texture(t, (float(q.x + 2 * q.y) + 0.5) / 4.0);
}
