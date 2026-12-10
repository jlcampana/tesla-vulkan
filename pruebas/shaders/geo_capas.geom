#version 450
// El triángulo en las capas 0 y 1, con color distinto en cada una
layout(triangles) in;
layout(triangle_strip, max_vertices = 6) out;
layout(location = 0) out vec4 o;
void main()
{
   for (int l = 0; l < 2; l++) {
      for (int i = 0; i < 3; i++) {
         gl_Position = gl_in[i].gl_Position;
         gl_Layer = l;
         o = vec4(l == 0 ? 1.0 : 0.0, l == 1 ? 1.0 : 0.0, 0.0, 1.0);
         EmitVertex();
      }
      EndPrimitive();
   }
}
