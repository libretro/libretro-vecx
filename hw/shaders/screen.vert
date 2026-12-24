#version 450
/* screen.vert: one triangle over the whole frame, for encode.frag. */
void main()
{
   vec2 uv = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
   gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);
}
