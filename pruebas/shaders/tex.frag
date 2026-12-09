#version 450
layout(binding = 1) uniform sampler2D tex;
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_color;
void main()
{
   o_color = texture(tex, v_uv);
}
