#version 450
// SSBO en el fragment shader: array con índice calculado, buffer dinámico y length()
layout(set = 0, binding = 1) readonly buffer C { uint c[]; } cs[2];
layout(set = 0, binding = 2) readonly buffer D { uint k; uint d[]; };
layout(location = 0) flat in uint n;
layout(location = 0) out uvec4 o;
void main()
{
   uint x = uint(gl_FragCoord.x), y = uint(gl_FragCoord.y);
   o = uvec4(cs[x & 1u].c[y % 4u], d[x % 3u] + k, n, uint(cs[(x >> 1) & 1u].c.length()));
}
