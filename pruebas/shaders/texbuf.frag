#version 450
// Texel buffer uniforme: los 16 texels del patrón 4×4, cada uno en un cuadro de 16×16 píxeles
layout(binding = 1) uniform samplerBuffer tb;
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_color;
void main()
{
   ivec2 p = ivec2(gl_FragCoord.xy) / 16;
   o_color = texelFetch(tb, p.x + 4 * p.y);
}
