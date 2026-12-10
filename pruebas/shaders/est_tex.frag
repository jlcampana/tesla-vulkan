#version 450
// Textura con coordenadas del color (xy), para el sampler con anisotropía
layout(binding = 0) uniform sampler2D t;
layout(location = 0) in vec4 v_col;
layout(location = 0) out vec4 o0;
void main()
{
   o0 = texture(t, v_col.xy);
}
