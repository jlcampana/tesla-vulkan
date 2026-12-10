#version 450
// El triángulo en los viewports 0..3, con un rojo distinto en cada uno
layout(triangles) in;
layout(triangle_strip, max_vertices = 12) out;
layout(location = 0) out vec4 o;
void main()
{
   for (int v = 0; v < 4; v++) {
      for (int i = 0; i < 3; i++) {
         gl_Position = gl_in[i].gl_Position;
         gl_ViewportIndex = v;
         o = vec4(float(v + 1) * 0.2, 0.0, 0.0, 1.0);
         EmitVertex();
      }
      EndPrimitive();
   }
}
