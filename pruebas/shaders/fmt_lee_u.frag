#version 450
// Lee el texel (1,1) tal cual (sin filtrar) y lo saca como float
layout(binding = 0) uniform usampler2D t;
layout(location = 0) out vec4 o;
void main()
{
   o = vec4(texelFetch(t, ivec2(1, 1), 0));
}
