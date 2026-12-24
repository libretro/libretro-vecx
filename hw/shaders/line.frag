#version 450
/* line.frag: the beam's dot, in the phosphor's colour. */
layout(set = 1, binding = 0) uniform sampler2D u_dot;

layout(location = 0) in vec2 v_uv;
layout(location = 1) in vec4 v_color;
layout(location = 0) out vec4 o_color;

void main()
{
   o_color = v_color * texture(u_dot, v_uv).r;
}
