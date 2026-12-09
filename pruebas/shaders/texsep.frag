#version 450
// Imagen y sampler por separado (enlaces 1 y 2)
layout(binding = 1) uniform texture2D tex;
layout(binding = 2) uniform sampler smp;
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_color;
void main()
{
   o_color = texture(sampler2D(tex, smp), v_uv);
}
