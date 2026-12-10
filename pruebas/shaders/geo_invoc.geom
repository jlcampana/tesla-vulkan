#version 450
// 4 invocaciones: cada una pone el punto en su cuadrante con un rojo distinto
layout(points, invocations = 4) in;
layout(triangle_strip, max_vertices = 4) out;
layout(location = 0) out vec4 o;
void main()
{
   vec2 centro = vec2((gl_InvocationID & 1) - 0.5, (gl_InvocationID >> 1) - 0.5);
   for (int i = 0; i < 4; i++) {
      gl_Position = vec4(centro + vec2((i & 1) * 0.5 - 0.25, (i >> 1) * 0.5 - 0.25), 0.0, 1.0);
      o = vec4(float(gl_InvocationID + 1) * 0.2, 0.0, 0.0, 1.0);
      EmitVertex();
   }
}
