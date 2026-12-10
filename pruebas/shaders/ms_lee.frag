#version 450
// Lee las 4 muestras del píxel (texelFetch) y deja el componente c de cada una en r, g, b, a
layout(set = 0, binding = 0) uniform sampler2DMS t;
layout(push_constant) uniform P { int c; };
layout(location = 0) out vec4 o;
void main()
{
   ivec2 p = ivec2(gl_FragCoord.xy);
   o = vec4(texelFetch(t, p, 0)[c], texelFetch(t, p, 1)[c], texelFetch(t, p, 2)[c], texelFetch(t, p, 3)[c]);
}
