#version 450
/* line.vert: a corner of a vector's quad, pushed out from the beam's path
 * by the width of the pass (hw_rhi.h).  A brighter beam is a wider one.
 * hw_gl.c has the same in GLSL and as an ARB program, and on the CPU for
 * OpenGL 1.x. */
layout(location = 0) in vec2 a_pos;
layout(location = 1) in vec2 a_offset;
layout(location = 2) in vec4 a_beam;      /* intensity, u, v */
#ifdef MOTION
layout(location = 3) in vec2 a_motion;
#endif

#ifdef PUSH
layout(push_constant) uniform Pass
#else
layout(set = 0, binding = 0, std140) uniform Pass
#endif
{
   vec4 xform;
   vec4 width;
   vec4 color;
   vec4 motion;
} u;

#ifdef MOTION
layout(location = 0) out vec2 v_motion;
#else
layout(location = 0) out vec2 v_uv;
layout(location = 1) out vec4 v_color;
#endif

void main()
{
   gl_Position = vec4(a_pos * u.xform.xy + u.xform.zw
         + a_offset * (a_beam.x + 0.5) * u.width.xy, u.width.z, 1.0);
#ifdef MOTION
   v_motion = a_motion * u.motion.xy;
#else
   v_uv    = a_beam.yz * 127.5;
   v_color = u.color * a_beam.x;
#endif
}
