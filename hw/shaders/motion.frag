#version 450
/* motion.frag: for the frontend's temporal upscaler, how far away what is
 * drawn here was a frame ago, in pixels, +y down. */
layout(location = 0) in vec2 v_motion;
layout(location = 0) out vec4 o_motion;

void main()
{
   o_motion = vec4(v_motion, 0.0, 0.0);
}
