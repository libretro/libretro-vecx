/*
 * hw_gl.c: the OpenGL renderer, from OpenGL 1.1 to 4.x and OpenGL ES 2/3.
 *
 * One file, five ways of drawing the same quads, chosen by the Renderer
 * option (vhw_gl_mode):
 *
 *   GL1    fixed function and client arrays; the CPU does line.vert's work
 *   ARB2   ARB vertex and fragment programs over a vertex buffer
 *   ES2    GLSL 1.10 / GLSL ES 1.00
 *   ES3    GLSL 3.30 core / GLSL ES 3.00, a vertex array object, the
 *          stream mapped and written in place
 *   ES3.1  the same on a stream that stays mapped (buffer storage),
 *          falling back to ES3 where the context has none
 *
 * Every program is built in init; nothing is compiled at a draw, and
 * nothing is asked of the context there: no state is read back and
 * nothing waits for the GPU.  The API is declared here and resolved
 * through the frontend, so no OpenGL header is needed, nor, but for
 * OpenGL ES, a library.
 */
#ifdef HAVE_HW_GL

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stddef.h>
#include <stdint.h>

#include "libretro.h"
#include "hw_rhi.h"

#if defined(_WIN32)
#define GLAPI_CALL __stdcall
#else
#define GLAPI_CALL
#endif

typedef unsigned int  GLenum;
typedef unsigned int  GLuint;
typedef int           GLint;
typedef int           GLsizei;
typedef unsigned int  GLbitfield;
typedef float         GLfloat;
typedef unsigned char GLboolean;
typedef unsigned char GLubyte;
typedef char          GLchar;
typedef ptrdiff_t     GLsizeiptr;
typedef ptrdiff_t     GLintptr;
typedef void         *GLsync;

#define GL_TRIANGLES 0x0004
#define GL_COLOR_BUFFER_BIT 0x4000
#define GL_ONE 1
#define GL_ONE_MINUS_DST_ALPHA 0x0305
#define GL_CULL_FACE 0x0B44
#define GL_DEPTH_TEST 0x0B71
#define GL_STENCIL_TEST 0x0B90
#define GL_ALPHA_TEST 0x0BC0
#define GL_DITHER 0x0BD0
#define GL_BLEND 0x0BE2
#define GL_SCISSOR_TEST 0x0C11
#define GL_FUNC_ADD 0x8006
#define GL_UNPACK_ROW_LENGTH 0x0CF2
#define GL_UNPACK_ALIGNMENT 0x0CF5
#define GL_TEXTURE_2D 0x0DE1
#define GL_BYTE 0x1400
#define GL_UNSIGNED_BYTE 0x1401
#define GL_SHORT 0x1402
#define GL_UNSIGNED_SHORT 0x1403
#define GL_FLOAT 0x1406
#define GL_MODELVIEW 0x1700
#define GL_PROJECTION 0x1701
#define GL_RED 0x1903
#define GL_RGBA 0x1908
#define GL_LUMINANCE 0x1909
#define GL_INTENSITY 0x8049
#define GL_RENDERER 0x1F01
#define GL_VERSION 0x1F02
#define GL_EXTENSIONS 0x1F03
#define GL_MODULATE 0x2100
#define GL_TEXTURE_ENV_MODE 0x2200
#define GL_TEXTURE_ENV 0x2300
#define GL_NEAREST 0x2600
#define GL_LINEAR 0x2601
#define GL_TEXTURE_MAG_FILTER 0x2800
#define GL_TEXTURE_MIN_FILTER 0x2801
#define GL_TEXTURE_WRAP_S 0x2802
#define GL_TEXTURE_WRAP_T 0x2803
#define GL_CLAMP 0x2900
#define GL_VERTEX_ARRAY 0x8074
#define GL_COLOR_ARRAY 0x8076
#define GL_TEXTURE_COORD_ARRAY 0x8078
#define GL_CLAMP_TO_EDGE 0x812F
#define GL_NUM_EXTENSIONS 0x821D
#define GL_R8 0x8229
#define GL_TEXTURE0 0x84C0
#define GL_VERTEX_PROGRAM_ARB 0x8620
#define GL_FRAGMENT_PROGRAM_ARB 0x8804
#define GL_PROGRAM_FORMAT_ASCII_ARB 0x8875
#define GL_PROGRAM_ERROR_POSITION_ARB 0x864B
#define GL_RGBA16F 0x881A
#define GL_ARRAY_BUFFER 0x8892
#define GL_ELEMENT_ARRAY_BUFFER 0x8893
#define GL_WRITE_ONLY 0x88B9
#define GL_STREAM_DRAW 0x88E0
#define GL_STATIC_DRAW 0x88E4
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_VERTEX_SHADER 0x8B31
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS 0x8B82
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_FRAMEBUFFER 0x8D40
#define GL_MAP_WRITE_BIT 0x0002
#define GL_MAP_INVALIDATE_BUFFER_BIT 0x0008
#define GL_MAP_PERSISTENT_BIT 0x0040
#define GL_MAP_COHERENT_BIT 0x0080
#define GL_SYNC_GPU_COMMANDS_COMPLETE 0x9117
#define GL_SYNC_FLUSH_COMMANDS_BIT 0x0001
#define GL_TIMEOUT_EXPIRED 0x911B

#define GLF(ret, name, args) static ret (GLAPI_CALL *q##name) args;
#define GLF_ES2(ret, name, args) GLF(ret, name, args)
#include "hw_gl_funcs.h"
#undef GLF
#undef GLF_ES2

#ifdef HAVE_OPENGLES
/* An EGL older than 1.5 need not give out what is in the library itself:
 * those are linked, and taken from there when the frontend has none */
#define GLF(ret, name, args)
#define GLF_ES2(ret, name, args) extern ret GLAPI_CALL name args;
#include "hw_gl_funcs.h"
#undef GLF
#undef GLF_ES2
#endif

#define GL_SLOTS 4

/* a corner as OpenGL 1.x takes it */
typedef struct gl1_vertex
{
   float x, y, u, v;
   float color[4];
} gl1_vertex_t;

static struct
{
   enum vhw_renderer mode;
   int major, minor, core, es;
   int storage;                  /* the stream stays mapped */
   int map;                      /* it can be mapped for a frame, at least */
   GLuint program, vs, fs;
   GLint u_pass;
   GLuint arb_vp, arb_fp;
   GLuint vao;
   GLuint vbo[GL_SLOTS], ibo;
   void *mapped[GL_SLOTS];
   GLsync fence[GL_SLOTS];
   unsigned slot;
   unsigned cap;                 /* quads the stream holds */
   vhw_vertex_t *cpu_v;          /* where nothing can be mapped */
   gl1_vertex_t *gl1_v;
   unsigned short *cpu_i;
   GLuint dot[VHW_PASSES];
   /* with HDR: what is drawn into, and the program that encodes it into
    * the frontend's framebuffer */
   GLuint scene, scene_tex;
   unsigned scene_w, scene_h;
   GLuint encode, encode_vs, encode_fs;
   GLint u_grade;
} gl;

enum vhw_renderer vhw_gl_mode = VHW_ES2;

/* --- shaders ------------------------------------------------------------ */

/* shaders/line.vert */
static const char glsl_vs[] =
   "ATTR vec2 a_pos;\n"
   "ATTR vec2 a_offset;\n"
   "ATTR vec4 a_beam;\n"
   "uniform vec4 u_pass[3];\n"
   "VARY vec2 v_uv;\n"
   "VARY vec4 v_color;\n"
   "void main()\n"
   "{\n"
   "   gl_Position = vec4(a_pos * u_pass[0].xy + u_pass[0].zw\n"
   "      + a_offset * (a_beam.x + 0.5) * u_pass[1].xy, 0.0, 1.0);\n"
   "   v_uv    = a_beam.yz * 127.5;\n"
   "   v_color = u_pass[2] * a_beam.x;\n"
   "}\n";

/* shaders/line.frag */
static const char glsl_fs[] =
   "uniform sampler2D u_tex;\n"
   "VARY vec2 v_uv;\n"
   "VARY vec4 v_color;\n"
   "void main()\n"
   "{\n"
   "   FRAG = v_color * TEX(u_tex, v_uv).r;\n"
   "}\n";

/* shaders/screen.vert and encode.frag */
static const char glsl_encode_vs[] =
   "void main()\n"
   "{\n"
   "   vec2 uv = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));\n"
   "   gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);\n"
   "}\n";

static const char glsl_encode_fs1[] =
   "uniform sampler2D u_tex;\n"
   "uniform mat4 u_grade;\n"
   "void main()\n"
   "{\n"
   "   vec3 s = texelFetch(u_tex, ivec2(gl_FragCoord.xy), 0).rgb;\n"
   "   vec3 c = pow(clamp(s, vec3(0.0), vec3(u_grade[3].x)), vec3(2.4)) * u_grade[0].w;\n";
static const char glsl_encode_fs2[] =
   "   vec3 l = u_grade[0].xyz * c.r + u_grade[1].xyz * c.g + u_grade[2].xyz * c.b;\n"
   "   vec3 over = max(l - vec3(u_grade[1].w), vec3(0.0));\n"
   "   l = max(min(l, vec3(u_grade[1].w)) + u_grade[2].w * (vec3(1.0) - exp(-over / u_grade[2].w)), vec3(0.0));\n";
static const char glsl_encode_fs3[] =
   "   vec3 y = pow(min(l / 10000.0, vec3(1.0)), vec3(0.1593017578125));\n"
   "   FRAG = vec4(pow((vec3(0.8359375) + 18.8515625 * y) / (vec3(1.0) + 18.6875 * y), vec3(78.84375)), 1.0);\n"
   "}\n";

static const char arb_vs[] =
   "!!ARBvp1.0\n"
   "PARAM xform = program.local[0];\n"
   "PARAM width = program.local[1];\n"
   "PARAM color = program.local[2];\n"
   "PARAM one = { 0.0, 0.0, 0.0, 1.0 };\n"
   "ATTRIB beam = vertex.attrib[2];\n"
   "TEMP p, w;\n"
   "MAD p.xy, vertex.attrib[0], xform, xform.zwzw;\n"
   "ADD w.x, beam.x, 0.5;\n"
   "MUL w.xy, w.x, width;\n"
   "MAD p.xy, vertex.attrib[1], w, p;\n"
   "MOV p.zw, one;\n"
   "MOV result.position, p;\n"
   "MUL result.texcoord[0], beam.yzzw, 127.5;\n"
   "MUL result.texcoord[1], color, beam.x;\n"
   "END\n";

static const char arb_fs[] =
   "!!ARBfp1.0\n"
   "TEMP t;\n"
   "TEX t, fragment.texcoord[0], texture[0], 2D;\n"
   "MUL result.color, fragment.texcoord[1], t.x;\n"
   "END\n";

/* --- start -------------------------------------------------------------- */

/* a function pointer and an object pointer are not each other's in C89:
 * the entry point is copied into its slot */
static void gl_bind(void *slot, const char *name)
{
   retro_proc_address_t p = vhw_render_cb.get_proc_address(name);
   memcpy(slot, &p, sizeof(p));
}

static void gl_load(void)
{
#ifdef HAVE_OPENGLES
#define GLF_ES2(ret, name, args) \
   gl_bind(&q##name, #name); \
   if (!q##name) \
      q##name = name;
#else
#define GLF_ES2(ret, name, args) GLF(ret, name, args)
#endif
#define GLF(ret, name, args) \
   gl_bind(&q##name, #name);
#include "hw_gl_funcs.h"
#undef GLF
#undef GLF_ES2
   /* the names they went by before they were core */
   if (!qglGenBuffers)
   {
      gl_bind(&qglGenBuffers, "glGenBuffersARB");
      gl_bind(&qglBindBuffer, "glBindBufferARB");
      gl_bind(&qglBufferData, "glBufferDataARB");
      gl_bind(&qglDeleteBuffers, "glDeleteBuffersARB");
   }
   if (!qglMapBuffer || !qglUnmapBuffer)
   {
      gl_bind(&qglMapBuffer, "glMapBufferARB");
      gl_bind(&qglUnmapBuffer, "glUnmapBufferARB");
   }
   if (!qglMapBuffer || !qglUnmapBuffer)
   {
      gl_bind(&qglMapBuffer, "glMapBufferOES");
      gl_bind(&qglUnmapBuffer, "glUnmapBufferOES");
   }
   if (!qglBindFramebuffer)
      gl_bind(&qglBindFramebuffer, "glBindFramebufferEXT");
   if (!qglActiveTexture)
      gl_bind(&qglActiveTexture, "glActiveTextureARB");
   if (!qglBlendEquation)
      gl_bind(&qglBlendEquation, "glBlendEquationEXT");
   if (!qglBufferStorage)
      gl_bind(&qglBufferStorage, "glBufferStorageEXT");
   if (!qglVertexAttribPointer)
   {
      gl_bind(&qglVertexAttribPointer, "glVertexAttribPointerARB");
      gl_bind(&qglEnableVertexAttribArray, "glEnableVertexAttribArrayARB");
      gl_bind(&qglDisableVertexAttribArray, "glDisableVertexAttribArrayARB");
   }
}

static int gl_has_ext(const char *name)
{
   size_t len = strlen(name);
   const char *e;
   if (gl.major >= 3 && qglGetStringi)
   {
      GLint n = 0, i;
      qglGetIntegerv(GL_NUM_EXTENSIONS, &n);
      for (i = 0; i < n; i++)
      {
         e = (const char *)qglGetStringi(GL_EXTENSIONS, (GLuint)i);
         if (e && !strcmp(e, name))
            return 1;
      }
      return 0;
   }
   e = (const char *)qglGetString(GL_EXTENSIONS);
   while (e && (e = strstr(e, name)) != NULL)
   {
      if (e[len] == ' ' || e[len] == 0)
         return 1;
      e += len;
   }
   return 0;
}

static GLuint gl_shader(GLenum type, const char **parts, GLsizei count)
{
   GLint ok = 0;
   GLuint s = qglCreateShader(type);
   qglShaderSource(s, count, parts, NULL);
   qglCompileShader(s);
   qglGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok)
   {
      char log[400];
      log[0] = 0;
      qglGetShaderInfoLog(s, sizeof(log), NULL, log);
      vhw_log("vecx: OpenGL shader: %s\n", log);
      qglDeleteShader(s);
      return 0;
   }
   return s;
}

static GLuint gl_link(GLuint vs, GLuint fs)
{
   GLint ok = 0;
   GLuint p;
   if (!vs || !fs)
      return 0;
   p = qglCreateProgram();
   qglAttachShader(p, vs);
   qglAttachShader(p, fs);
   qglBindAttribLocation(p, 0, "a_pos");
   qglBindAttribLocation(p, 1, "a_offset");
   qglBindAttribLocation(p, 2, "a_beam");
   qglLinkProgram(p);
   qglGetProgramiv(p, GL_LINK_STATUS, &ok);
   if (!ok)
   {
      char log[400];
      log[0] = 0;
      qglGetProgramInfoLog(p, sizeof(log), NULL, log);
      vhw_log("vecx: OpenGL program: %s\n", log);
      qglDeleteProgram(p);
      return 0;
   }
   /* the dot, or the scene, is on unit 0 */
   qglUseProgram(p);
   qglUniform1i(qglGetUniformLocation(p, "u_tex"), 0);
   qglUseProgram(0);
   return p;
}

static int gl_build_glsl(void)
{
   const char *parts[4];
   const char *pv, *pf;

   if (gl.mode == VHW_ES2)
   {
      pv = gl.es ? "#version 100\n#define ATTR attribute\n#define VARY varying\n"
         : "#version 110\n#define ATTR attribute\n#define VARY varying\n";
      pf = gl.es ? "#version 100\nprecision mediump float;\n#define VARY varying\n"
         "#define TEX texture2D\n#define FRAG gl_FragColor\n"
         : "#version 110\n#define VARY varying\n"
         "#define TEX texture2D\n#define FRAG gl_FragColor\n";
   }
   else
   {
      pv = gl.es ? "#version 300 es\n#define ATTR in\n#define VARY out\n"
         : "#version 330 core\n#define ATTR in\n#define VARY out\n";
      pf = gl.es ? "#version 300 es\nprecision mediump float;\n#define VARY in\n"
         "#define TEX texture\nout vec4 o_color;\n#define FRAG o_color\n"
         : "#version 330 core\n#define VARY in\n"
         "#define TEX texture\nout vec4 o_color;\n#define FRAG o_color\n";
   }
   parts[0]   = pv;
   parts[1]   = glsl_vs;
   gl.vs      = gl_shader(GL_VERTEX_SHADER, parts, 2);
   parts[0]   = pf;
   parts[1]   = glsl_fs;
   gl.fs      = gl_shader(GL_FRAGMENT_SHADER, parts, 2);
   gl.program = gl_link(gl.vs, gl.fs);
   if (!gl.program)
      return 0;
   gl.u_pass  = qglGetUniformLocation(gl.program, "u_pass");
   if (!vhw_hdr)
      return 1;
   parts[0]     = pv;
   parts[1]     = glsl_encode_vs;
   gl.encode_vs = gl_shader(GL_VERTEX_SHADER, parts, 2);
   parts[0]     = pf;
   parts[1]     = glsl_encode_fs1;
   parts[2]     = glsl_encode_fs2;
   parts[3]     = glsl_encode_fs3;
   gl.encode_fs = gl_shader(GL_FRAGMENT_SHADER, parts, 4);
   gl.encode    = gl_link(gl.encode_vs, gl.encode_fs);
   if (!gl.encode)
      return 0;
   gl.u_grade   = qglGetUniformLocation(gl.encode, "u_grade");
   return 1;
}

static int gl_arb(GLenum type, GLuint *program, const char *text)
{
   GLint pos = -1;
   qglGenProgramsARB(1, program);
   qglBindProgramARB(type, *program);
   qglProgramStringARB(type, GL_PROGRAM_FORMAT_ASCII_ARB, (GLsizei)strlen(text), text);
   qglGetIntegerv(GL_PROGRAM_ERROR_POSITION_ARB, &pos);
   qglBindProgramARB(type, 0);
   if (pos == -1)
      return 1;
   vhw_log("vecx: ARB %s program error at %d\n",
         type == GL_VERTEX_PROGRAM_ARB ? "vertex" : "fragment", (int)pos);
   return 0;
}

static void gl_dots(void)
{
   GLint clamp = (gl.major == 1 && gl.minor < 2 && !gl.es) ? GL_CLAMP : GL_CLAMP_TO_EDGE;
   /* fixed function multiplies alpha by the texture's: intensity has one */
   GLint inside  = gl.core ? GL_R8 : gl.mode == VHW_GL1 ? GL_INTENSITY : GL_LUMINANCE;
   GLenum format = gl.core ? GL_RED : GL_LUMINANCE;
   int i;
   qglGenTextures(VHW_PASSES, gl.dot);
   qglPixelStorei(GL_UNPACK_ALIGNMENT, 1);
   if (!gl.es || gl.major >= 3)
      qglPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
   for (i = 0; i < VHW_PASSES; i++)
   {
      qglBindTexture(GL_TEXTURE_2D, gl.dot[i]);
      qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, clamp);
      qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, clamp);
      qglTexImage2D(GL_TEXTURE_2D, 0, inside, VHW_DOT_SIZE, VHW_DOT_SIZE, 0,
            format, GL_UNSIGNED_BYTE, vhw_dot[i]);
   }
   qglBindTexture(GL_TEXTURE_2D, 0);
   qglPixelStorei(GL_UNPACK_ALIGNMENT, 4);
}

static int gl_init(void)
{
   const char *ver, *p;
   GLsizeiptr isize = (GLsizeiptr)(VHW_QUADS_PER_DRAW * 6 * sizeof(unsigned short));

   memset(&gl, 0, sizeof(gl));
   gl_load();
   if (!qglGetString || !qglDrawElements)
      return 0;
   ver = (const char *)qglGetString(GL_VERSION);
   if (!ver)
      return 0;
   gl.es = strstr(ver, "OpenGL ES") != NULL;
   for (p = ver; *p && (*p < '0' || *p > '9'); p++) ;
   sscanf(p, "%d.%d", &gl.major, &gl.minor);
   gl.mode = vhw_gl_mode;

   /* a mode the context cannot carry steps down to one it can */
   if (gl.mode == VHW_ES31 || gl.mode == VHW_ES3)
   {
      if (gl.major < 3 || !qglCreateShader || !qglGenVertexArrays || !qglMapBufferRange
            || !qglUnmapBuffer)
      {
         /* a core profile has none of what is below */
         if (vhw_render_cb.context_type == RETRO_HW_CONTEXT_OPENGL_CORE)
            return 0;
         gl.mode = VHW_ES2;
      }
   }
   if (gl.mode == VHW_ES31)
      gl.storage = qglBufferStorage && qglFenceSync && qglClientWaitSync && qglDeleteSync
         && ((!gl.es && (gl.major > 4 || (gl.major == 4 && gl.minor >= 4)))
               || gl_has_ext(gl.es ? "GL_EXT_buffer_storage" : "GL_ARB_buffer_storage"));
   if (gl.mode == VHW_ES2 && !gl.es
         && (gl.major < 2 || !qglCreateShader || !qglGenBuffers))
      gl.mode = VHW_ARB2;
   if (gl.mode == VHW_ARB2 && (!qglGenProgramsARB || !qglGenBuffers || !qglVertexAttribPointer
            || !gl_has_ext("GL_ARB_vertex_program") || !gl_has_ext("GL_ARB_fragment_program")))
      gl.mode = VHW_GL1;
   if (gl.mode == VHW_GL1 && !qglVertexPointer)
      return 0;
   gl.core = gl.mode == VHW_ES3 || gl.mode == VHW_ES31;
   if (vhw_hdr && (gl.es || !gl.core || !qglGenFramebuffers || !qglDrawArrays))
   {
      vhw_log("vecx: this OpenGL context cannot draw HDR\n");
      return 0;
   }
   /* ES 2.0 has it as an extension, whose entry point may be there without */
   gl.map = gl.core || (gl.mode != VHW_GL1 && qglMapBuffer && qglUnmapBuffer
         && (!gl.es || gl_has_ext("GL_OES_mapbuffer")));

   vhw_log("vecx: OpenGL %.100s (%.100s), drawing as %s\n", ver,
         (const char *)qglGetString(GL_RENDERER),
         gl.mode == VHW_GL1  ? "OpenGL 1.x, fixed function" :
         gl.mode == VHW_ARB2 ? "ARB2" :
         gl.mode == VHW_ES2  ? "ES2" :
         gl.mode == VHW_ES3  ? "ES3" :
         gl.storage ? "ES3.1, persistent stream" : "ES3.1, mapped stream");

   if (gl.mode == VHW_ARB2)
   {
      if (!gl_arb(GL_VERTEX_PROGRAM_ARB, &gl.arb_vp, arb_vs)
            || !gl_arb(GL_FRAGMENT_PROGRAM_ARB, &gl.arb_fp, arb_fs))
         return 0;
   }
   else if (gl.mode != VHW_GL1 && !gl_build_glsl())
      return 0;
   gl_dots();
   if (gl.core)
   {
      qglGenVertexArrays(1, &gl.vao);
      qglBindVertexArray(gl.vao);
   }
   gl.cpu_i = (unsigned short *)malloc((size_t)isize);
   if (!gl.cpu_i)
      return 0;
   vhw_fill_indices(gl.cpu_i);
   if (gl.mode != VHW_GL1)
   {
      qglGenBuffers(1, &gl.ibo);
      qglBindBuffer(GL_ELEMENT_ARRAY_BUFFER, gl.ibo);
      qglBufferData(GL_ELEMENT_ARRAY_BUFFER, isize, gl.cpu_i, GL_STATIC_DRAW);
      free(gl.cpu_i);
      gl.cpu_i = NULL;
      if (gl.core)
         qglBindVertexArray(0);
      else
         qglBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
   }
   vhw_gl_mode = gl.mode;
   return 1;
}

static void gl_stream_free(void)
{
   int i;
   for (i = 0; i < GL_SLOTS; i++)
   {
      if (gl.fence[i])
         qglDeleteSync(gl.fence[i]);
      if (gl.mapped[i])
      {
         qglBindBuffer(GL_ARRAY_BUFFER, gl.vbo[i]);
         qglUnmapBuffer(GL_ARRAY_BUFFER);
         qglBindBuffer(GL_ARRAY_BUFFER, 0);
      }
      /* what the GPU still reads lives on until it has */
      if (gl.vbo[i])
         qglDeleteBuffers(1, &gl.vbo[i]);
      gl.fence[i]  = NULL;
      gl.mapped[i] = NULL;
      gl.vbo[i]    = 0;
   }
   free(gl.cpu_v);
   free(gl.gl1_v);
   gl.cpu_v = NULL;
   gl.gl1_v = NULL;
   gl.cap   = 0;
}

static void gl_deinit(void)
{
   gl_stream_free();
   free(gl.cpu_i);
   if (gl.ibo)       qglDeleteBuffers(1, &gl.ibo);
   if (gl.dot[0])    qglDeleteTextures(VHW_PASSES, gl.dot);
   if (gl.scene)
   {
      qglDeleteFramebuffers(1, &gl.scene);
      qglDeleteTextures(1, &gl.scene_tex);
   }
   if (gl.program)   qglDeleteProgram(gl.program);
   if (gl.vs)        qglDeleteShader(gl.vs);
   if (gl.fs)        qglDeleteShader(gl.fs);
   if (gl.encode)    qglDeleteProgram(gl.encode);
   if (gl.encode_vs) qglDeleteShader(gl.encode_vs);
   if (gl.encode_fs) qglDeleteShader(gl.encode_fs);
   if (gl.arb_vp)    qglDeleteProgramsARB(1, &gl.arb_vp);
   if (gl.arb_fp)    qglDeleteProgramsARB(1, &gl.arb_fp);
   if (gl.vao)       qglDeleteVertexArrays(1, &gl.vao);
   memset(&gl, 0, sizeof(gl));
}

/* --- the frame ---------------------------------------------------------- */

static int gl_stream_make(unsigned quads)
{
   GLsizeiptr size;
   int i;

   gl_stream_free();
   quads += quads / 2 + 1024;
   size   = (GLsizeiptr)quads * 4 * (GLsizeiptr)sizeof(vhw_vertex_t);
   if (gl.storage)
   {
      GLbitfield flags = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
      for (i = 0; i < GL_SLOTS; i++)
      {
         qglGenBuffers(1, &gl.vbo[i]);
         qglBindBuffer(GL_ARRAY_BUFFER, gl.vbo[i]);
         qglBufferStorage(GL_ARRAY_BUFFER, size, NULL, flags);
         gl.mapped[i] = qglMapBufferRange(GL_ARRAY_BUFFER, 0, size, flags);
         if (!gl.mapped[i])
            break;
      }
      qglBindBuffer(GL_ARRAY_BUFFER, 0);
      if (i == GL_SLOTS)
      {
         gl.cap = quads;
         return 1;
      }
      gl_stream_free();
      gl.storage = 0;
   }
   if (gl.mode != VHW_GL1)
      qglGenBuffers(1, &gl.vbo[0]);
   if (!gl.map)
   {
      gl.cpu_v = (vhw_vertex_t *)malloc((size_t)size);
      if (!gl.cpu_v)
         return 0;
   }
   if (gl.mode == VHW_GL1)
   {
      gl.gl1_v = (gl1_vertex_t *)malloc(sizeof(gl1_vertex_t) * quads * 4);
      if (!gl.gl1_v)
         return 0;
   }
   gl.cap = quads;
   return 1;
}

static vhw_vertex_t *gl_frame_begin(unsigned width, unsigned height, unsigned quads)
{
   GLsizeiptr size;
   void *to = NULL;
   (void)width; (void)height;

   if (quads > gl.cap && !gl_stream_make(quads))
      return NULL;
   if (gl.storage)
   {
      unsigned next = (gl.slot + 1) % GL_SLOTS;
      if (gl.fence[next])
      {
         /* looked at, not waited for: with every slot still being read
          * the frame is not drawn */
         if (qglClientWaitSync(gl.fence[next], GL_SYNC_FLUSH_COMMANDS_BIT, 0) == GL_TIMEOUT_EXPIRED)
            return NULL;
         qglDeleteSync(gl.fence[next]);
         gl.fence[next] = NULL;
      }
      gl.slot = next;
      return (vhw_vertex_t *)gl.mapped[next];
   }
   if (!gl.map)
      return gl.cpu_v;
   /* new memory each frame, so the last one's draws are not waited for */
   size = (GLsizeiptr)quads * 4 * (GLsizeiptr)sizeof(vhw_vertex_t);
   qglBindBuffer(GL_ARRAY_BUFFER, gl.vbo[0]);
   qglBufferData(GL_ARRAY_BUFFER, size, NULL, GL_STREAM_DRAW);
   to = gl.core ? qglMapBufferRange(GL_ARRAY_BUFFER, 0, size,
            GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT)
      : qglMapBuffer(GL_ARRAY_BUFFER, GL_WRITE_ONLY);
   qglBindBuffer(GL_ARRAY_BUFFER, 0);
   return (vhw_vertex_t *)to;
}

/* what line.vert does, for OpenGL 1.x.  A colour above 1 would be cut
 * off there: the pass is drawn as many times as it takes. */
static int gl1_expand(const vhw_frame_t *f, const vhw_pass_t *p)
{
   const vhw_vertex_t *v = gl.cpu_v;
   gl1_vertex_t *to      = gl.gl1_v;
   unsigned n            = f->num_quads * 4;
   float most            = p->color[3] * (127.0f / 255.0f);
   int times             = most > 1.0f ? (int)(most + 0.999f) : 1;
   float share           = 1.0f / (255.0f * (float)times);
   for (; n; n--, v++, to++)
   {
      float beam = (float)v->intensity;
      float wide = (beam / 255.0f + 0.5f) / 32767.0f;
      to->x = (float)v->x / 32767.0f * p->xform[0] + p->xform[2] + (float)v->ox * wide * p->width[0];
      to->y = (float)v->y / 32767.0f * p->xform[1] + p->xform[3] + (float)v->oy * wide * p->width[1];
      to->u = (float)v->u * 0.5f;
      to->v = (float)v->v * 0.5f;
      to->color[0] = p->color[0] * beam * share;
      to->color[1] = p->color[1] * beam * share;
      to->color[2] = p->color[2] * beam * share;
      to->color[3] = p->color[3] * beam * share;
   }
   return times;
}

/* the corners from this quad on */
static void gl_pointers(unsigned quad)
{
   if (gl.mode == VHW_GL1)
   {
      const gl1_vertex_t *v = gl.gl1_v + quad * 4;
      GLsizei stride        = (GLsizei)sizeof(*v);
      qglVertexPointer(2, GL_FLOAT, stride, &v->x);
      qglTexCoordPointer(2, GL_FLOAT, stride, &v->u);
      qglColorPointer(4, GL_FLOAT, stride, v->color);
   }
   else
   {
      GLsizei stride   = (GLsizei)sizeof(vhw_vertex_t);
      uintptr_t base   = (uintptr_t)quad * 4 * sizeof(vhw_vertex_t);
      qglVertexAttribPointer(0, 2, GL_SHORT, 1, stride, (const void *)(base + offsetof(vhw_vertex_t, x)));
      qglVertexAttribPointer(1, 2, GL_SHORT, 1, stride, (const void *)(base + offsetof(vhw_vertex_t, ox)));
      qglVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, 1, stride, (const void *)(base + offsetof(vhw_vertex_t, intensity)));
   }
}

static void gl_quads(unsigned count, int times)
{
   unsigned at;
   int i;
   for (at = 0; at < count; at += VHW_QUADS_PER_DRAW)
   {
      unsigned n = count - at;
      if (n > VHW_QUADS_PER_DRAW)
         n = VHW_QUADS_PER_DRAW;
      if (at || count > VHW_QUADS_PER_DRAW)
         gl_pointers(at);
      for (i = 0; i < times; i++)
         qglDrawElements(GL_TRIANGLES, (GLsizei)(n * 6), GL_UNSIGNED_SHORT, gl.cpu_i);
   }
}

/* what is drawn into with HDR; the frame's size changed: an event */
static int gl_scene_make(unsigned w, unsigned h)
{
   if (!gl.scene)
   {
      qglGenFramebuffers(1, &gl.scene);
      qglGenTextures(1, &gl.scene_tex);
   }
   qglBindTexture(GL_TEXTURE_2D, gl.scene_tex);
   qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   qglTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   qglTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, (GLsizei)w, (GLsizei)h, 0, GL_RGBA, GL_FLOAT, NULL);
   qglBindFramebuffer(GL_FRAMEBUFFER, gl.scene);
   qglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, gl.scene_tex, 0);
   gl.scene_w = w;
   gl.scene_h = h;
   return qglCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
}

static void gl_frame_end(const vhw_frame_t *f)
{
   int i, ready = 1;

   /* the stream, off the CPU's hands */
   if (gl.mode != VHW_GL1)
   {
      qglBindBuffer(GL_ARRAY_BUFFER, gl.vbo[gl.slot]);
      if (gl.cpu_v)
         qglBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)f->num_quads * 4 * (GLsizeiptr)sizeof(vhw_vertex_t),
               gl.cpu_v, GL_STREAM_DRAW);
      else if (!gl.storage)
         qglUnmapBuffer(GL_ARRAY_BUFFER);
   }

   if (qglActiveTexture)
      qglActiveTexture(GL_TEXTURE0);
   if (gl.core && qglBindSampler)
      qglBindSampler(0, 0);
   if (!vhw_hdr)
   {
      if (qglBindFramebuffer)
         qglBindFramebuffer(GL_FRAMEBUFFER, (GLuint)vhw_render_cb.get_current_framebuffer());
   }
   else if (gl.scene_w == f->width && gl.scene_h == f->height)
      qglBindFramebuffer(GL_FRAMEBUFFER, gl.scene);
   else
      ready = gl_scene_make(f->width, f->height);

   qglDisable(GL_CULL_FACE);
   qglDisable(GL_DEPTH_TEST);
   qglDisable(GL_STENCIL_TEST);
   qglDisable(GL_DITHER);
   qglColorMask(1, 1, 1, 1);
   qglViewport(0, 0, (GLsizei)f->width, (GLsizei)f->height);
   /* the frontend's framebuffer may be larger than the frame: clearing
    * only that much of it is less to write, and to a tiler less to load */
   qglEnable(GL_SCISSOR_TEST);
   qglScissor(0, 0, (GLsizei)f->width, (GLsizei)f->height);
   qglClearColor(0.0f, 0.0f, 0.0f, f->clear_alpha);
   qglClear(GL_COLOR_BUFFER_BIT);
   qglDisable(GL_SCISSOR_TEST);

   if (f->num_quads && ready)
   {
      qglEnable(GL_BLEND);
      if (qglBlendEquation)
         qglBlendEquation(GL_FUNC_ADD);
      if (gl.core)
         qglBindVertexArray(gl.vao);
      else if (gl.ibo)
         qglBindBuffer(GL_ELEMENT_ARRAY_BUFFER, gl.ibo);
      if (gl.mode == VHW_GL1)
      {
         qglEnable(GL_TEXTURE_2D);
         qglDisable(GL_ALPHA_TEST);
         qglTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
         qglMatrixMode(GL_PROJECTION);
         qglLoadIdentity();
         qglMatrixMode(GL_MODELVIEW);
         qglLoadIdentity();
         qglEnableClientState(GL_VERTEX_ARRAY);
         qglEnableClientState(GL_TEXTURE_COORD_ARRAY);
         qglEnableClientState(GL_COLOR_ARRAY);
      }
      else
      {
         for (i = 0; i < 3; i++)
            qglEnableVertexAttribArray((GLuint)i);
         if (gl.mode == VHW_ARB2)
         {
            qglEnable(GL_VERTEX_PROGRAM_ARB);
            qglEnable(GL_FRAGMENT_PROGRAM_ARB);
            qglBindProgramARB(GL_VERTEX_PROGRAM_ARB, gl.arb_vp);
            qglBindProgramARB(GL_FRAGMENT_PROGRAM_ARB, gl.arb_fp);
         }
         else
            qglUseProgram(gl.program);
      }
      gl_pointers(0);

      for (i = f->glow ? VHW_GLOW : VHW_LINE; i < VHW_PASSES; i++)
      {
         const vhw_pass_t *p = &f->pass[i];
         int times           = 1;
         if (gl.mode == VHW_GL1)
            times = gl1_expand(f, p);
         else if (gl.mode == VHW_ARB2)
         {
            qglProgramLocalParameter4fvARB(GL_VERTEX_PROGRAM_ARB, 0, p->xform);
            qglProgramLocalParameter4fvARB(GL_VERTEX_PROGRAM_ARB, 1, p->width);
            qglProgramLocalParameter4fvARB(GL_VERTEX_PROGRAM_ARB, 2, p->color);
         }
         else
            qglUniform4fv(gl.u_pass, 3, p->xform);
         qglBindTexture(GL_TEXTURE_2D, gl.dot[i]);
         /* the glow fades out as it nears the most it may add, which the
          * alpha it is drawn over counts up to */
         qglBlendFunc(i == VHW_GLOW ? GL_ONE_MINUS_DST_ALPHA : GL_ONE, GL_ONE);
         gl_quads(f->num_quads, times);
      }

      /* leave the context as a frontend expects to find it */
      qglDisable(GL_BLEND);
      if (gl.mode == VHW_GL1)
      {
         qglDisableClientState(GL_VERTEX_ARRAY);
         qglDisableClientState(GL_TEXTURE_COORD_ARRAY);
         qglDisableClientState(GL_COLOR_ARRAY);
         qglDisable(GL_TEXTURE_2D);
      }
      else
      {
         for (i = 0; i < 3; i++)
            qglDisableVertexAttribArray((GLuint)i);
         if (gl.mode == VHW_ARB2)
         {
            qglDisable(GL_VERTEX_PROGRAM_ARB);
            qglDisable(GL_FRAGMENT_PROGRAM_ARB);
         }
      }
   }

   if (vhw_hdr)
   {
      /* the frame as HDR10, from what was drawn */
      qglBindFramebuffer(GL_FRAMEBUFFER, (GLuint)vhw_render_cb.get_current_framebuffer());
      qglBindVertexArray(gl.vao);
      qglUseProgram(gl.encode);
      qglUniformMatrix4fv(gl.u_grade, 1, 0, f->grade);
      qglBindTexture(GL_TEXTURE_2D, gl.scene_tex);
      qglDrawArrays(GL_TRIANGLES, 0, 3);
   }

   qglBindTexture(GL_TEXTURE_2D, 0);
   if (gl.program)
      qglUseProgram(0);
   if (gl.core)
      qglBindVertexArray(0);
   else if (gl.ibo)
      qglBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
   if (gl.mode != VHW_GL1)
      qglBindBuffer(GL_ARRAY_BUFFER, 0);
   if (gl.storage)
      gl.fence[gl.slot] = qglFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
}

const vhw_backend_t vhw_backend_gl =
{
   "OpenGL", 0, 1, gl_init, gl_deinit, gl_frame_begin, gl_frame_end
};

#endif /* HAVE_HW_GL */
