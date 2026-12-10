#version 450
// textureGather: desplazamiento (0,0), (-1,-1) / (1,0) leyendo el verde, y uno calculado (-1,0)
layout(binding = 1) uniform sampler2D t;
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_color;
void main()
{
   ivec2 q = ivec2(gl_FragCoord.xy) / 32;
   int k = q.x + 2 * q.y;
   vec2 c = vec2(0.5);
   if (k == 0)
      o_color = textureGather(t, c);
   else if (k == 1)
      o_color = textureGatherOffset(t, c, ivec2(-1, -1));
   else if (k == 2)
      o_color = textureGatherOffset(t, c, ivec2(1, 0), 1);
   else
      o_color = textureGatherOffset(t, c, q - ivec2(2, 1));
}
