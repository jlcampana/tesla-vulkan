#version 450
// Junto a la arista entre +X y +Z: con filtro lineal, sin costuras mezcla las dos caras
layout(binding = 1) uniform samplerCube t;
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_color;
void main()
{
   o_color = texture(t, vec3(1.0, 0.0, 0.999));
}
