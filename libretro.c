#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "libretro.h"
#include "osint.h"
#include "vecx.h"
#include "vecx_psg.h"
#include "e6809.h"
#include "libretro_core_options.h"
#ifdef HAVE_HW_RENDER
#include "hw/hw_main.h"
#endif

#define STANDARD_BIOS

#ifdef STANDARD_BIOS
#include "bios/system.h"
#else
#ifdef FAST_BIOS
#include "bios/fast.h"
#else
#include "bios/skip.h"
#endif
#endif

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

/* the most pixels the software renderer draws */
#if defined(_3DS) || defined(RETROFW)
#define BUFSZ 135300
#else
#define BUFSZ 2164800
#endif

#define SAMPLERATE_PSG 187500
#define SIZE_ABUF 3800
#define CART_SIZE 65536

extern unsigned char vecx_ram[1024];

static retro_log_printf_t log_cb;
static retro_video_refresh_t video_cb;
static retro_input_poll_t poll_cb;
static retro_input_state_t input_state_cb;
static retro_environment_t environ_cb;
static retro_audio_sample_t audio_cb;
static retro_audio_sample_batch_t audio_batch_cb;

/* the sound of a retro_run, interleaved stereo, as it is handed over */
static int16_t outbuf[SIZE_ABUF << 1];

static float SHIFTX = 0.0f;
static float SHIFTY = 0.0f;
static float SCALEX = 1.0f;
static float SCALEY = 1.0f;

/* --- the software renderer's --- */
static int WIDTH  = 330;
static int HEIGHT = 410;
static unsigned char point_size = 1;
/* Where a frame is drawn when the frontend lends no memory for it.  With
 * a hardware renderer that could not start it takes 32-bit pixels. */
#ifdef HAVE_HW_RENDER
static uint32_t framebuffer[BUFSZ];
#else
static uint16_t framebuffer[BUFSZ];
#endif
static uint32_t shades[32];      /* the greys in the frontend's format */
static enum retro_pixel_format pixel_format = RETRO_PIXEL_FORMAT_0RGB1555;

/* --- the frame --- */
static const void *frame_data;   /* what this retro_run hands over; NULL: the last again */
static size_t frame_pitch;
static unsigned frame_width  = 330;
static unsigned frame_height = 410;
static unsigned max_width, max_height;   /* what the frontend was told */
static bool frame_shown;         /* one was handed over since the game was loaded */
static bool can_dupe;
#ifdef HAVE_HW_RENDER
static bool upscaler_sets_size;
#endif

/* Empty stubs */
void retro_set_controller_port_device(unsigned port, unsigned device) {}
void retro_cheat_reset(void) {}
void retro_cheat_set(unsigned index, bool enabled, const char *code){}
unsigned retro_get_region(void) { return RETRO_REGION_PAL; }
unsigned retro_api_version(void) { return RETRO_API_VERSION; }
bool retro_load_game_special(unsigned game_type, const struct retro_game_info *info, size_t num_info) { return false; }

void retro_deinit(void) { }

void *retro_get_memory_data(unsigned id)
{
   if (id == RETRO_MEMORY_SYSTEM_RAM)
      return vecx_ram;
   return NULL;
}

size_t retro_get_memory_size(unsigned id)
{
   if (id == RETRO_MEMORY_SYSTEM_RAM)
      return 1024;
   return 0;
}

/* setters */
void retro_set_environment(retro_environment_t cb)
{
   environ_cb = cb;
   libretro_set_core_options(environ_cb);
}

void retro_set_video_refresh(retro_video_refresh_t cb) { video_cb = cb; }
void retro_set_audio_sample(retro_audio_sample_t cb)   { audio_cb = cb; }
void retro_set_input_poll(retro_input_poll_t cb)       { poll_cb = cb; }
void retro_set_input_state(retro_input_state_t cb)     { input_state_cb = cb; }
void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) { audio_batch_cb = cb; }

void retro_get_system_info(struct retro_system_info *info)
{
   memset(info, 0, sizeof(*info));
   info->library_name = "VecX";
#ifndef GIT_VERSION
#define GIT_VERSION ""
#endif
   info->library_version = "1.2" GIT_VERSION;
   info->need_fullpath = false;
   info->valid_extensions = "bin|vec";
}

static bool hardware_draws(void)
{
#ifdef HAVE_HW_RENDER
   return vhw_selected() && !vhw_failed();
#else
   return false;
#endif
}

/* the size the options ask for */
static void wanted_size(unsigned *width, unsigned *height)
{
   *width  = (unsigned)WIDTH;
   *height = (unsigned)HEIGHT;
#ifdef HAVE_HW_RENDER
   if (hardware_draws())
   {
      *width  = vhw_settings.width;
      *height = vhw_settings.height;
   }
#endif
}

void retro_get_system_av_info(struct retro_system_av_info *info)
{
   wanted_size(&max_width, &max_height);
   memset(info, 0, sizeof(*info));
   info->timing.fps            = 50.0;
   info->timing.sample_rate    = SAMPLERATE_PSG;
   info->geometry.base_width   = 330;
   info->geometry.base_height  = 410;
   info->geometry.max_width    = max_width;
   info->geometry.max_height   = max_height;
   info->geometry.aspect_ratio = 33.0f / 41.0f;
}

/* --- options ------------------------------------------------------------ */

static const char *get_variable(const char *key, const char *def)
{
   struct retro_variable var;
   var.key   = key;
   var.value = NULL;
   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      return var.value;
   return def;
}

#ifdef HAVE_HW_RENDER
static void show_option(const char *key, bool visible)
{
   struct retro_core_option_display display;
   display.key     = key;
   display.visible = visible;
   environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY, &display);
}

static void show_options(void)
{
   static const char *const hardware_only[] =
   {
      "vecx_color_format", "vecx_line_brightness", "vecx_line_width", "vecx_line_color",
      "vecx_bloom_brightness", "vecx_bloom_width"
   };
   bool hw = hardware_draws();
   unsigned i;
   for (i = 0; i < ARRAY_SIZE(hardware_only); i++)
      show_option(hardware_only[i], hw);
   show_option("vecx_res_multi", !hw);
   /* does nothing while the frontend's upscaler sets the size */
   show_option("vecx_res_hw", hw && !upscaler_sets_size);
}

static void check_hw_variables(void)
{
   static const struct { const char *name; float r, g, b; } colors[] =
   {
      { "White",   1.0f,   1.0f,   1.0f },
      { "Green",   0.267f, 1.0f,   0.267f },
      { "Cyan",    0.267f, 1.0f,   1.0f },
      { "Yellow",  1.0f,   1.0f,   0.267f },
      { "Magenta", 1.0f,   0.267f, 1.0f },
      { "Red",     1.0f,   0.267f, 0.267f },
      { "Blue",    0.267f, 0.267f, 1.0f }
   };
   vhw_settings_t *s = &vhw_settings;
   const char *color = get_variable("vecx_line_color", "White");
   unsigned w = 0, h = 0, i;
   int value;

   if (sscanf(get_variable("vecx_res_hw", "824x1024"), "%ux%u", &w, &h) == 2
         && w && h && w <= 8192 && h <= 8192)
   {
      s->width  = w;
      s->height = h;
   }
   value              = atoi(get_variable("vecx_bloom_brightness", "4"));
   s->glow_max        = (value < 0 ? 4 : value) * 0.05f;
   value              = atoi(get_variable("vecx_line_brightness", "4"));
   s->line_brightness = (value <= 0 ? 4 : value) * 54.0f;
   value              = atoi(get_variable("vecx_line_width", "4"));
   s->line_width      = (value <= 0 ? 4 : value) * 18.75f;
   value              = atoi(get_variable("vecx_bloom_width", "8x"));
   s->glow_width      = (float)(value <= 0 ? 8 : value);
   for (i = 0; i < ARRAY_SIZE(colors); i++)
      if (!strcmp(color, colors[i].name))
      {
         s->tint[0] = colors[i].r;
         s->tint[1] = colors[i].g;
         s->tint[2] = colors[i].b;
      }
   s->scale_x = SCALEX;
   s->scale_y = SCALEY;
   s->shift_x = SHIFTX;
   s->shift_y = SHIFTY;
}
#endif

static void check_variables(void)
{
   int multi = atoi(get_variable("vecx_res_multi", "1"));

   if (multi < 1)
      multi = 1;
   if (multi > 4)
      multi = 4;
   while (multi * 330 * multi * 410 > BUFSZ)
      multi--;
   WIDTH      = 330 * multi;
   HEIGHT     = 410 * multi;
   point_size = multi == 1 ? 1 : multi == 4 ? 3 : 2;

   SCALEX = (float)atof(get_variable("vecx_scale_x", "1"));
   SCALEY = (float)atof(get_variable("vecx_scale_y", "1"));
   SHIFTX = 0.5f * (1.0f - SCALEX) + (float)atof(get_variable("vecx_shift_x", "0")) / 2.0f;
   SHIFTY = 0.5f * (1.0f - SCALEY) + (float)atof(get_variable("vecx_shift_y", "0")) / 2.0f;
#ifdef HAVE_HW_RENDER
   check_hw_variables();
#endif
}

/* The options changed while a game runs.  A frame larger than the
 * frontend was told to expect needs it told again first. */
static void update_variables(void)
{
   unsigned w, h;
   check_variables();
   wanted_size(&w, &h);
   if (w > max_width || h > max_height)
   {
      struct retro_system_av_info info;
      retro_get_system_av_info(&info);
      environ_cb(RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO, &info);
   }
}

/* --- pixels ------------------------------------------------------------- */

#ifdef HAVE_HW_RENDER
static bool get_hdr(struct retro_hdr_metadata *m)
{
   memset(m, 0, sizeof(*m));
   m->version = 1;
   m->size    = sizeof(*m);
   return environ_cb(RETRO_ENVIRONMENT_GET_HDR_METADATA, m)
      && (m->source_formats & RETRO_HDR_SOURCE_FORMAT_HDR10_2101010);
}
#endif

static bool set_pixel_format(enum retro_pixel_format format)
{
   if (!environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &format))
      return false;
   pixel_format = format;
   return true;
}

/* The software renderer's thirty-two greys, as the frontend's format has
 * them.  Only a hardware renderer that could not start leaves it drawing
 * in 32 bits: the format cannot be changed any more by then. */
static void make_shades(void)
{
   uint32_t i;
   for (i = 0; i < 32; i++)
   {
      switch (pixel_format)
      {
         case RETRO_PIXEL_FORMAT_RGB565:
            shades[i] = i << 11 | i << 6 | (i >> 4) << 5 | i;
            break;
         case RETRO_PIXEL_FORMAT_0RGB1555:
            shades[i] = i << 10 | i << 5 | i;
            break;
#ifdef HAVE_HW_RENDER
         case RETRO_PIXEL_FORMAT_HDR10_2101010:
         {
            struct retro_hdr_metadata m;
            double y, white = 200.0;
            uint32_t code;
            if (get_hdr(&m) && m.paper_white_nits > 0.0f)
               white = m.paper_white_nits;
            y         = pow(pow(i / 31.0, 2.4) * white / 10000.0, 0.1593017578125);
            y         = pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), 78.84375);
            code      = (uint32_t)(y * 1023.0 + 0.5);
            shades[i] = code << 20 | code << 10 | code;
            break;
         }
#endif
         default:
            shades[i] = (i << 3 | i >> 2) * 0x010101u;
            break;
      }
   }
}

static void negotiate_video(void)
{
#ifdef HAVE_HW_RENDER
   if (vhw_negotiate(environ_cb, log_cb, get_variable("vecx_renderer", "auto")))
   {
      struct retro_hdr_metadata m;
      if (!strcmp(get_variable("vecx_color_format", "24bit"), "hdr10") && vhw_can_hdr())
      {
         if (get_hdr(&m) && set_pixel_format(RETRO_PIXEL_FORMAT_HDR10_2101010))
         {
            vhw_set_hdr(m.paper_white_nits, m.max_nits, m.expand_gamut);
            return;
         }
         log_cb(RETRO_LOG_INFO, "vecx: the frontend does not take HDR10; drawing in 24-bit colour.\n");
      }
      if (set_pixel_format(RETRO_PIXEL_FORMAT_XRGB8888))
         return;
   }
#endif
   /* the frontend takes RGB565 as it is, and has to convert 0RGB1555 */
   if (!set_pixel_format(RETRO_PIXEL_FORMAT_RGB565))
   {
      pixel_format = RETRO_PIXEL_FORMAT_0RGB1555;
      set_pixel_format(RETRO_PIXEL_FORMAT_0RGB1555);
   }
}

static void fallback_log(enum retro_log_level level, const char *fmt, ...)
{
}

void retro_init(void)
{
   unsigned level = 5;
   struct retro_log_callback log;
   if (environ_cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &log))
      log_cb = log.log;
   else
      log_cb = fallback_log;

   can_dupe = false;
   if (!environ_cb(RETRO_ENVIRONMENT_GET_CAN_DUPE, &can_dupe))
      can_dupe = false;
   environ_cb(RETRO_ENVIRONMENT_SET_PERFORMANCE_LEVEL, &level);

   vecx_snd_set_buffer(outbuf);
}

size_t retro_serialize_size(void)
{
   return vecx_statesz();
}

bool retro_serialize(void *data, size_t size)
{
   return vecx_serialize((char*)data, size);
}

bool retro_unserialize(const void *data, size_t size)
{
#ifdef HAVE_HW_RENDER
   vhw_cut();
#endif
   return vecx_deserialize((char*)data, size);
}

bool retro_load_game(const struct retro_game_info *info)
{
   const unsigned char *data;
   unsigned b;
   struct retro_input_descriptor desc[] = {
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT,  "Left" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_UP,    "Up" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_DOWN,  "Down" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT, "Right" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B,     "2" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A,     "1" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_X,     "3" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y,     "4" },
      { 0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X, "Analog X" },
      { 0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y, "Analog Y" },

      { 1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT,  "Left" },
      { 1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_UP,    "Up" },
      { 1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_DOWN,  "Down" },
      { 1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT, "Right" },
      { 1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B,     "2" },
      { 1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A,     "1" },
      { 1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_X,     "3" },
      { 1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y,     "4" },
      { 1, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X, "Analog X" },
      { 1, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y, "Analog Y" },

      { 0 }
   };

   if (!info || !info->data || !info->size || info->size > CART_SIZE)
      return false;

   check_variables();
   negotiate_video();
   make_shades();
#ifdef HAVE_HW_RENDER
   upscaler_sets_size = false;
   show_options();
#endif
   environ_cb(RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS, desc);

   frame_data   = NULL;
   frame_shown  = false;
   wanted_size(&frame_width, &frame_height);

   /* start with a fresh BIOS copy */
   memcpy(rom, bios_data, bios_data_size);

   data = (const unsigned char *)info->data;
   for (b = 0; b < CART_SIZE; b++)
      set_cart(b, b < info->size ? data[b] : 0);

   vecx_reset();
   return true;
}

void retro_unload_game(void)
{
   unsigned b;
#ifdef HAVE_HW_RENDER
   vhw_unload();
#endif
   for (b = 0; b < CART_SIZE; b++)
      set_cart(b, 0);
   vecx_reset();
}

void retro_reset(void)
{
#ifdef HAVE_HW_RENDER
   vhw_cut();
#endif
   vecx_reset();
}

/* --- the software renderer ---------------------------------------------- */

/* The memory may be the frontend's, and mapped from the GPU's: it is
 * written and never read, and nothing is written outside the picture. */
#define SOFTWARE_LINES(name, pixel) \
static void name(pixel *to, int pitch, int x0, int y0, int x1, int y1, pixel col) \
{ \
   /* .X. at 2 and .XX. at 3, which has its middle up and to the left \
    * XXX          XXXX \
    * .X.          XXXX \
    *              .XX. */ \
   int dx  = abs(x1 - x0), sx = x0 < x1 ? 1 : -1; \
   int dy  = abs(y1 - y0), sy = y0 < y1 ? 1 : -1; \
   int err = (dx > dy ? dx : -dy) / 2; \
   int lo  = point_size == 1 ? 0 : -1; \
   int hi  = point_size == 3 ? 2 : -lo; \
   for (;;) \
   { \
      int e2 = err; \
      int px, py; \
      for (py = lo; py <= hi; py++) \
         for (px = lo; px <= hi; px++) \
         { \
            int x = x0 + px, y = y0 + py; \
            if (x < 0 || x >= WIDTH || y < 0 || y >= HEIGHT) \
               continue; \
            if (point_size == 2 ? (px && py) \
                  : ((px == lo || px == hi) && (py == lo || py == hi) && lo != hi)) \
               continue; \
            to[y * pitch + x] = col; \
         } \
      if (x0 == x1 && y0 == y1) \
         break; \
      if (e2 > -dx) \
      { \
         err -= dy; \
         x0  += sx; \
      } \
      if (e2 < dy) \
      { \
         err += dx; \
         y0  += sy; \
      } \
   } \
}

SOFTWARE_LINES(draw_line16, uint16_t)
#ifdef HAVE_HW_RENDER
SOFTWARE_LINES(draw_line32, uint32_t)
#endif

/* Draws into the memory the frontend lends for the frame, if it lends
 * any: nothing is then copied on the way to the screen. */
static void draw_software(const vector_t *list, long count)
{
   bool wide    = pixel_format != RETRO_PIXEL_FORMAT_RGB565
               && pixel_format != RETRO_PIXEL_FORMAT_0RGB1555;
   size_t row   = (size_t)WIDTH * (wide ? 4 : 2);
   size_t pitch = row;
   void *to     = framebuffer;
   int step, y;
   long i;

   if (can_dupe)
   {
      struct retro_framebuffer lent;
      memset(&lent, 0, sizeof(lent));
      lent.width        = (unsigned)WIDTH;
      lent.height       = (unsigned)HEIGHT;
      lent.access_flags = RETRO_MEMORY_ACCESS_WRITE;
      if (environ_cb(RETRO_ENVIRONMENT_GET_CURRENT_SOFTWARE_FRAMEBUFFER, &lent)
            && lent.data && lent.format == pixel_format && lent.pitch >= row
            && !(lent.pitch % (wide ? 4 : 2)))
      {
         to    = lent.data;
         pitch = lent.pitch;
      }
   }
   if (pitch == row)
      memset(to, 0, row * (size_t)HEIGHT);
   else
      for (y = 0; y < HEIGHT; y++)
         memset((char *)to + (size_t)y * pitch, 0, row);

   step = (int)(pitch / (wide ? 4 : 2));
   for (i = 0; i < count; i++)
   {
      int x0, y0, x1, y1;
      if (list[i].color >= VECTREX_COLORS)
         continue;
      x0 = (int)(((float)list[i].x0 / (float)ALG_MAX_X * SCALEX + SHIFTX) * (float)WIDTH);
      x1 = (int)(((float)list[i].x1 / (float)ALG_MAX_X * SCALEX + SHIFTX) * (float)WIDTH);
      y0 = (int)(((float)list[i].y0 / (float)ALG_MAX_Y * SCALEY + SHIFTY) * (float)HEIGHT);
      y1 = (int)(((float)list[i].y1 / (float)ALG_MAX_Y * SCALEY + SHIFTY) * (float)HEIGHT);
      /* seven bits of brightness into five */
#ifdef HAVE_HW_RENDER
      if (wide)
         draw_line32((uint32_t *)to, step, x0, y0, x1, y1, shades[list[i].color >> 2]);
      else
#endif
         draw_line16((uint16_t *)to, step, x0, y0, x1, y1, (uint16_t)shades[list[i].color >> 2]);
   }
   frame_data   = to;
   frame_pitch  = pitch;
   frame_width  = (unsigned)WIDTH;
   frame_height = (unsigned)HEIGHT;
}

static void draw_frame(const vector_t *list, long count, const vector_t *before, long before_count)
{
#ifdef HAVE_HW_RENDER
   if (hardware_draws())
   {
      if (pixel_format == RETRO_PIXEL_FORMAT_HDR10_2101010)
      {
         /* the frontend's settings may have moved */
         struct retro_hdr_metadata m;
         if (get_hdr(&m))
            vhw_set_hdr(m.paper_white_nits, m.max_nits, m.expand_gamut);
      }
      frame_pitch = 0;
      frame_data  = vhw_draw(list, count, before, before_count) ? RETRO_HW_FRAME_BUFFER_VALID : NULL;
      vhw_frame_size(&frame_width, &frame_height);
      return;
   }
#endif
   draw_software(list, count);
}

/* The emulator finished a picture: vectors_draw is it, and vectors_erse
 * the one before */
void osint_render(void)
{
   draw_frame(vectors_draw, vector_draw_cnt, vectors_erse, vector_erse_cnt);
}

/* NOTE: issue with this core atm. (and thus, emulation) is partly input
 * (lightpens, analog axes etc. plugged into the different ports)
 * and statemanagement (as in, there is none currently) */

void retro_run(void)
{
   bool updated    = false;
   uint8_t buttons = 0xff;

   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &updated) && updated)
      update_variables();

   /* poll input and update states;
      buttons (snd_regs[14], 4 buttons/pl => 4 bits starting from LSB, |= for rel. &= ~ for push)
      analog stick (alg_jch0, alg_jch1, => -1 (0x00) .. 0 (0x80) .. 1 (0xff)) */
   poll_cb();

   /* Player 1 */
   alg_jch0 = 128;
   if (input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT))
      alg_jch0 = 0x00;
   else if (input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT))
      alg_jch0 = 0xff;

   alg_jch1 = 128;
   if (input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_UP))
      alg_jch1 = 0xff;
   else if (input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_DOWN))
      alg_jch1 = 0x00;

   if (alg_jch0 == 128 && alg_jch1 == 128)
   {
      alg_jch0 = (unsigned)(128 + input_state_cb(0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X) / 256);
      alg_jch1 = (unsigned)(128 - input_state_cb(0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y) / 256);
   }

   if (input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A ))
      buttons &= ~0x01;
   if (input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B ))
      buttons &= ~0x02;
   if (input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_X ))
      buttons &= ~0x04;
   if (input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y ))
      buttons &= ~0x08;

   /* Player 2 */
   alg_jch2 = 128;
   if (input_state_cb(1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT))
      alg_jch2 = 0x00;
   else if (input_state_cb(1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT))
      alg_jch2 = 0xff;

   alg_jch3 = 128;
   if (input_state_cb(1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_UP))
      alg_jch3 = 0xff;
   else if (input_state_cb(1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_DOWN))
      alg_jch3 = 0x00;

   if (alg_jch2 == 128 && alg_jch3 == 128)
   {
      alg_jch2 = (unsigned)(128 + input_state_cb(1, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X) / 256);
      alg_jch3 = (unsigned)(128 - input_state_cb(1, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y) / 256);
   }

   if (input_state_cb(1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A ))
      buttons &= ~0x10;
   if (input_state_cb(1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B ))
      buttons &= ~0x20;
   if (input_state_cb(1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_X ))
      buttons &= ~0x40;
   if (input_state_cb(1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y ))
      buttons &= ~0x80;

   vecx_psg_io_wr(buttons);

   /* 1500000 / 1000 * 20 cycles.  The screen is redrawn every 50000 of
    * them, so some of these end with no new picture: the last one is then
    * shown again, by a NULL where the frontend knows what that means. */
   frame_data = NULL;
   vecx_emu(30000);

   if (!frame_data && !frame_shown)
      draw_frame(NULL, 0, NULL, 0);
   if (!frame_data && !can_dupe && frame_shown)
      frame_data = hardware_draws() ? RETRO_HW_FRAME_BUFFER_VALID : (const void *)framebuffer;
   if (frame_data)
      frame_shown = true;
   video_cb(frame_data, frame_width, frame_height, frame_pitch);

#ifdef HAVE_HW_RENDER
   if (upscaler_sets_size != (vhw_upscaling() != 0))
   {
      upscaler_sets_size = !upscaler_sets_size;
      show_options();
   }
#endif
}

void vecx_snd_push(unsigned samps)
{
   audio_batch_cb(outbuf, samps);
}
