#version 450
// Array de 4 capas: cada cuadrante lee una capa
layout(binding = 1) uniform sampler2DArray t;
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_color;
void main()
{
   ivec2 q = ivec2(gl_FragCoord.xy) / 32;
   o_color = texture(t, vec3(0.5, 0.5, float(q.x + 2 * q.y)));
}
