#version 450
// Instancias: cada instancia pinta una columna de 16 px (la de gl_InstanceIndex) con su color (atributo por
// instancia). Las posiciones salen de gl_VertexIndex: las 6 primeras quedan fuera de la pantalla, así que solo
// se ve algo si gl_VertexIndex incluye firstVertex / vertexOffset.
layout(location = 0) in vec3 color;
layout(location = 0) out vec3 v_color;
const vec2 q[12] = vec2[](vec2(5, 5), vec2(5, 5), vec2(5, 5), vec2(5, 5), vec2(5, 5), vec2(5, 5),
                          vec2(0, 0), vec2(1, 0), vec2(0, 1), vec2(1, 0), vec2(1, 1), vec2(0, 1));
void main()
{
   vec2 p = q[gl_VertexIndex];
   float x0 = -1.0 + 0.5 * float(gl_InstanceIndex);
   gl_Position = vec4(x0 + p.x * 0.5, -1.0 + p.y * 2.0, 0.5, 1.0);
   v_color = color;
}
