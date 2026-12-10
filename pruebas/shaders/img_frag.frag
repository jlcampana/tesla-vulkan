#version 450
// imageLoad en el fragment shader (se baja a texelFetch); rojo si imageSize no cuadra
layout(rgba8, set = 0, binding = 0) uniform readonly image2D im;
layout(location = 0) out vec4 o;
void main()
{
   if (imageSize(im) != ivec2(64, 48))
      o = vec4(1, 0, 0, 1);
   else
      o = imageLoad(im, ivec2(gl_FragCoord.xy));
}
