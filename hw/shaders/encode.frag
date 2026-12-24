#version 450
/* encode.frag: the frame as HDR10.  What was drawn is the picture as an
 * SDR one is, white at 1, with everything brighter than that still there:
 * lines that cross, points the beam rests on.  Here it becomes light, in
 * the frontend's primaries, is rolled off toward the display's peak, and
 * becomes ST.2084 (PQ) code values. */
#ifdef PUSH
layout(push_constant) uniform Grade
#else
layout(set = 0, binding = 0, std140) uniform Grade
#endif
{
   mat4 grade;       /* xyz: what red, green and blue light are there;
                      * w: paper white in nits, the roll-off's knee, its range.
                      * [3].x: the brightest signal taken */
} u;
layout(set = 1, binding = 0) uniform sampler2D u_scene;

layout(location = 0) out vec4 o_color;

void main()
{
   vec3 s = texelFetch(u_scene, ivec2(gl_FragCoord.xy), 0).rgb;
   vec3 c = pow(clamp(s, vec3(0.0), vec3(u.grade[3].x)), vec3(2.4)) * u.grade[0].w;
   vec3 l = u.grade[0].xyz * c.r + u.grade[1].xyz * c.g + u.grade[2].xyz * c.b;
   vec3 over = max(l - vec3(u.grade[1].w), vec3(0.0));
   l = max(min(l, vec3(u.grade[1].w)) + u.grade[2].w * (vec3(1.0) - exp(-over / u.grade[2].w)), vec3(0.0));
   vec3 y = pow(min(l / 10000.0, vec3(1.0)), vec3(0.1593017578125));
   o_color = vec4(pow((vec3(0.8359375) + 18.8515625 * y) / (vec3(1.0) + 18.6875 * y), vec3(78.84375)), 1.0);
}
