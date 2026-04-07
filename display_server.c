/*
 * display_server.c — Native x86_64 display server for webOS PDK runner
 *
 * Receives framebuffer data and GL commands from ARM game (via POSIX SHM),
 * renders using SDL2 + native OpenGL on the host GPU, and sends input events
 * back to the game.
 *
 * Supports two rendering paths:
 * 1. Framebuffer relay: ARM game writes pixels to SHM, we texture-blit them
 * 2. GL command relay: ARM game serializes GLES 1.1 commands, we replay them
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <signal.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <sched.h>
#include <math.h>
/* Ensure GL prototypes for GL 1.4+ functions */
#ifndef GL_GLEXT_PROTOTYPES
#define GL_GLEXT_PROTOTYPES
#endif
#include <SDL2/SDL.h>
#include <GL/gl.h>
#include <GL/glext.h>

#include "pdk_gl_cmd.h"
#include "pdk_input.h"
#include "pvrtc_decode.h"

/* --- Framebuffer SHM (for 2D SDL games) --- */
#define FB_SHM_NAME   "/webos_pdk_fb"
#define FB_SHM_SIZE   (8 * 1024 * 1024)  /* 8MB */

/*
 * FB SHM layout:
 *   [0..3]   uint32_t width
 *   [4..7]   uint32_t height
 *   [8..11]  uint32_t pitch
 *   [12..15] uint32_t bpp (bytes per pixel)
 *   [16..19] uint32_t frame_ready
 *   [20..23] uint32_t format (SDL pixel format)
 *   [24..27] uint32_t back_buffer_offset (for double buffering)
 *   [28..63] reserved
 *   [64..]   pixel data (front buffer)
 *   [64 + w*h*bpp ..] pixel data (back buffer)
 */
#define FB_HEADER_SIZE   64

/* Default window size (TouchPad resolution) */
#define DEFAULT_WIDTH   1024
#define DEFAULT_HEIGHT  768

/* --- Audio SHM --- */
#define AUDIO_SHM_NAME  "/webos_pdk_audio"
#define AUDIO_SHM_SIZE  (256 * 1024)  /* 256KB ring buffer */

/*
 * Audio SHM layout:
 *   [0..3]   uint32_t sample_rate
 *   [4..7]   uint32_t channels
 *   [8..11]  uint32_t format (SDL audio format)
 *   [12..15] uint32_t write_pos
 *   [16..19] uint32_t read_pos
 *   [20..23] uint32_t buffer_size (data region size)
 *   [24..27] uint32_t active (1 = audio stream open)
 *   [28..63] reserved
 *   [64..]   audio sample data (ring buffer)
 */
#define AUDIO_HEADER_SIZE 64
#define AUDIO_DATA_SIZE   (AUDIO_SHM_SIZE - AUDIO_HEADER_SIZE)

/* Globals */
static SDL_Window *window = NULL;
static SDL_GLContext gl_context = NULL;
static void *fb_shm = NULL;
static void *gl_cmd_shm = NULL;
static void *input_shm = NULL;
static void *audio_shm = NULL;
static int running = 1;
static int use_gl_relay = 0;
static int rotate_mode = 0;   /* 0=none, 1=CW(90°), 2=CCW(270°), 3=180° */
static int win_width = DEFAULT_WIDTH;
static int win_height = DEFAULT_HEIGHT;
static SDL_AudioDeviceID audio_dev = 0;
static int audio_opened = 0;

/* Rotation FBO — game renders here, then we blit to screen rotated */
static GLuint rot_fbo = 0;
static GLuint rot_tex = 0;
static GLuint rot_depth_rbo = 0;
static int rot_game_w = 0, rot_game_h = 0;  /* game's render resolution */

/* GL object ID mapping: ARM-side ID → server-side GL ID */
#define MAX_GL_IDS 4096
static GLuint tex_map[MAX_GL_IDS];
static GLuint fbo_map[MAX_GL_IDS];
static GLuint rbo_map[MAX_GL_IDS];
static GLuint vbo_map[MAX_GL_IDS];

static GLuint map_id(GLuint *map, GLuint arm_id) {
    if (arm_id == 0) return 0;
    if (arm_id < MAX_GL_IDS) return map[arm_id] ? map[arm_id] : arm_id;
    return arm_id;
}
#define map_texture(id)      map_id(tex_map, (id))
#define map_framebuffer(id)  map_id(fbo_map, (id))
#define map_renderbuffer(id) map_id(rbo_map, (id))
#define map_buffer(id)       map_id(vbo_map, (id))

/* GL extension function pointers */
static PFNGLGENFRAMEBUFFERSPROC      pglGenFramebuffers = NULL;
static PFNGLDELETEFRAMEBUFFERSPROC   pglDeleteFramebuffers = NULL;
static PFNGLBINDFRAMEBUFFERPROC      pglBindFramebuffer = NULL;
static PFNGLFRAMEBUFFERTEXTURE2DPROC pglFramebufferTexture2D = NULL;
static PFNGLFRAMEBUFFERRENDERBUFFERPROC pglFramebufferRenderbuffer = NULL;
static PFNGLCHECKFRAMEBUFFERSTATUSPROC  pglCheckFramebufferStatus = NULL;
static PFNGLGENRENDERBUFFERSPROC     pglGenRenderbuffers = NULL;
static PFNGLDELETERENDERBUFFERSPROC  pglDeleteRenderbuffers = NULL;
static PFNGLBINDRENDERBUFFERPROC     pglBindRenderbuffer = NULL;
static PFNGLRENDERBUFFERSTORAGEPROC  pglRenderbufferStorage = NULL;
static PFNGLGENBUFFERSPROC           pglGenBuffers = NULL;
static PFNGLDELETEBUFFERSPROC        pglDeleteBuffers = NULL;
static PFNGLBINDBUFFERPROC           pglBindBuffer = NULL;
static PFNGLBUFFERDATAPROC           pglBufferData = NULL;
static PFNGLBUFFERSUBDATAPROC        pglBufferSubData = NULL;
static PFNGLACTIVETEXTUREPROC        pglActiveTexture = NULL;
static PFNGLCOMPRESSEDTEXIMAGE2DPROC pglCompressedTexImage2D = NULL;
static PFNGLCOMPRESSEDTEXSUBIMAGE2DPROC pglCompressedTexSubImage2D = NULL;
static PFNGLBLENDFUNCSEPARATEPROC    pglBlendFuncSeparate = NULL;
static PFNGLBLENDEQUATIONPROC        pglBlendEquation = NULL;
static PFNGLBLENDEQUATIONSEPARATEPROC pglBlendEquationSeparate = NULL;
static PFNGLGENERATEMIPMAPPROC       pglGenerateMipmap = NULL;

static void load_gl_extensions(void) {
    pglGenFramebuffers = (PFNGLGENFRAMEBUFFERSPROC)SDL_GL_GetProcAddress("glGenFramebuffers");
    pglDeleteFramebuffers = (PFNGLDELETEFRAMEBUFFERSPROC)SDL_GL_GetProcAddress("glDeleteFramebuffers");
    pglBindFramebuffer = (PFNGLBINDFRAMEBUFFERPROC)SDL_GL_GetProcAddress("glBindFramebuffer");
    pglFramebufferTexture2D = (PFNGLFRAMEBUFFERTEXTURE2DPROC)SDL_GL_GetProcAddress("glFramebufferTexture2D");
    pglFramebufferRenderbuffer = (PFNGLFRAMEBUFFERRENDERBUFFERPROC)SDL_GL_GetProcAddress("glFramebufferRenderbuffer");
    pglCheckFramebufferStatus = (PFNGLCHECKFRAMEBUFFERSTATUSPROC)SDL_GL_GetProcAddress("glCheckFramebufferStatus");
    pglGenRenderbuffers = (PFNGLGENRENDERBUFFERSPROC)SDL_GL_GetProcAddress("glGenRenderbuffers");
    pglDeleteRenderbuffers = (PFNGLDELETERENDERBUFFERSPROC)SDL_GL_GetProcAddress("glDeleteRenderbuffers");
    pglBindRenderbuffer = (PFNGLBINDRENDERBUFFERPROC)SDL_GL_GetProcAddress("glBindRenderbuffer");
    pglRenderbufferStorage = (PFNGLRENDERBUFFERSTORAGEPROC)SDL_GL_GetProcAddress("glRenderbufferStorage");
    pglGenBuffers = (PFNGLGENBUFFERSPROC)SDL_GL_GetProcAddress("glGenBuffers");
    pglDeleteBuffers = (PFNGLDELETEBUFFERSPROC)SDL_GL_GetProcAddress("glDeleteBuffers");
    pglBindBuffer = (PFNGLBINDBUFFERPROC)SDL_GL_GetProcAddress("glBindBuffer");
    pglBufferData = (PFNGLBUFFERDATAPROC)SDL_GL_GetProcAddress("glBufferData");
    pglBufferSubData = (PFNGLBUFFERSUBDATAPROC)SDL_GL_GetProcAddress("glBufferSubData");
    pglActiveTexture = (PFNGLACTIVETEXTUREPROC)SDL_GL_GetProcAddress("glActiveTexture");
    pglCompressedTexImage2D = (PFNGLCOMPRESSEDTEXIMAGE2DPROC)SDL_GL_GetProcAddress("glCompressedTexImage2D");
    pglCompressedTexSubImage2D = (PFNGLCOMPRESSEDTEXSUBIMAGE2DPROC)SDL_GL_GetProcAddress("glCompressedTexSubImage2D");
    pglBlendFuncSeparate = (PFNGLBLENDFUNCSEPARATEPROC)SDL_GL_GetProcAddress("glBlendFuncSeparate");
    pglBlendEquation = (PFNGLBLENDEQUATIONPROC)SDL_GL_GetProcAddress("glBlendEquation");
    pglBlendEquationSeparate = (PFNGLBLENDEQUATIONSEPARATEPROC)SDL_GL_GetProcAddress("glBlendEquationSeparate");
    pglGenerateMipmap = (PFNGLGENERATEMIPMAPPROC)SDL_GL_GetProcAddress("glGenerateMipmap");
}

/* --- SHM Setup --- */

static void *create_shm(const char *name, size_t size) {
    /* Clean up any stale SHM */
    shm_unlink(name);

    int fd = shm_open(name, O_CREAT | O_RDWR, 0666);
    if (fd < 0) { perror("shm_open"); return NULL; }
    if (ftruncate(fd, size) < 0) { perror("ftruncate"); close(fd); return NULL; }
    void *ptr = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (ptr == MAP_FAILED) { perror("mmap"); return NULL; }
    memset(ptr, 0, size);
    return ptr;
}

static void cleanup_shm(void) {
    if (fb_shm)      { munmap(fb_shm, FB_SHM_SIZE); shm_unlink(FB_SHM_NAME); }
    if (gl_cmd_shm)  { munmap(gl_cmd_shm, GL_SHM_SIZE); shm_unlink(GL_SHM_NAME); }
    if (input_shm)   { munmap(input_shm, INPUT_SHM_SIZE); shm_unlink(INPUT_SHM_NAME); }
    if (audio_shm)   { munmap(audio_shm, AUDIO_SHM_SIZE); shm_unlink(AUDIO_SHM_NAME); }
}

/* --- Audio Callback --- */

static void audio_callback(void *userdata, Uint8 *stream, int len) {
    (void)userdata;
    if (!audio_shm) { memset(stream, 0, len); return; }

    uint32_t *active = (uint32_t *)((char *)audio_shm + 24);
    if (!*active) { memset(stream, 0, len); return; }

    uint32_t *write_pos_ptr = (uint32_t *)((char *)audio_shm + 12);
    uint32_t *read_pos_ptr  = (uint32_t *)((char *)audio_shm + 16);
    uint32_t *buf_size_ptr  = (uint32_t *)((char *)audio_shm + 20);
    uint8_t  *audio_data    = (uint8_t *)audio_shm + AUDIO_HEADER_SIZE;

    uint32_t wp = *write_pos_ptr;
    uint32_t rp = *read_pos_ptr;
    uint32_t buf_size = *buf_size_ptr;
    if (buf_size == 0) buf_size = AUDIO_DATA_SIZE;

    uint32_t available = (wp >= rp) ? (wp - rp) : (buf_size - rp + wp);

    if ((int)available < len) {
        /* Underrun — fill with silence */
        if (available > 0) {
            uint32_t first = (buf_size - rp < available) ? buf_size - rp : available;
            memcpy(stream, audio_data + rp, first);
            if (first < available)
                memcpy(stream + first, audio_data, available - first);
            memset(stream + available, 0, len - available);
        } else {
            memset(stream, 0, len);
        }
        *read_pos_ptr = wp;
    } else {
        uint32_t first = buf_size - rp;
        if (first >= (uint32_t)len) {
            memcpy(stream, audio_data + rp, len);
        } else {
            memcpy(stream, audio_data + rp, first);
            memcpy(stream + first, audio_data, len - first);
        }
        *read_pos_ptr = (rp + len) % buf_size;
    }
}

/* --- Input --- */

static int input_dbg = 0;
static void push_input_event(InputEvent *ev) {
    if (!input_shm) return;
    uint32_t *widx = input_shm_write_idx(input_shm);
    uint32_t *ridx = input_shm_read_idx(input_shm);
    InputEvent *events = input_shm_events(input_shm);
    events[*widx % INPUT_QUEUE_SIZE] = *ev;
    __sync_synchronize();
    *widx = (*widx + 1);
    if (input_dbg < 30) {
        fprintf(stderr, "[INPUT] type=%u x=%d y=%d key=%u btn=%u w=%u r=%u\n",
                ev->type, ev->x, ev->y, ev->keycode, ev->button, *widx, *ridx);
        input_dbg++;
    }
}

/* Scale window coordinates to game coordinates, accounting for rotation */
static void scale_mouse(int wx, int wy, int32_t *gx, int32_t *gy) {
    /* Read the game's framebuffer resolution from FB SHM */
    int game_w = 0, game_h = 0;
    if (fb_shm) {
        uint32_t *hdr = (uint32_t *)fb_shm;
        game_w = hdr[0];
        game_h = hdr[1];
    }
    /* For GL relay, use rotation texture size as game dimensions */
    if (use_gl_relay && rot_game_w > 0 && rot_game_h > 0) {
        game_w = rot_game_w;
        game_h = rot_game_h;
    }
    /* Fall back if game hasn't set a mode yet */
    if (game_w <= 0 || game_h <= 0) {
        *gx = wx;
        *gy = wy;
        return;
    }

    if (rotate_mode == 1) {
        /* CW 90°: window (wx,wy) → game (wy, win_width - wx) */
        *gx = (int32_t)((float)wy / win_height * game_w);
        *gy = (int32_t)((float)(win_width - 1 - wx) / win_width * game_h);
    } else if (rotate_mode == 2) {
        /* CCW 90°: window (wx,wy) → game (win_height - wy, wx) */
        *gx = (int32_t)((float)(win_height - 1 - wy) / win_height * game_w);
        *gy = (int32_t)((float)wx / win_width * game_h);
    } else if (rotate_mode == 3) {
        /* 180°: window (wx,wy) → game (win_width - wx, win_height - wy) */
        *gx = (int32_t)((float)(win_width - 1 - wx) / win_width * game_w);
        *gy = (int32_t)((float)(win_height - 1 - wy) / win_height * game_h);
    } else {
        *gx = (int32_t)((float)wx / win_width * game_w);
        *gy = (int32_t)((float)wy / win_height * game_h);
    }
}

static void handle_sdl_events(void) {
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        InputEvent ie = {0};
        int32_t gx, gy;
        switch (e.type) {
            case SDL_QUIT:
                ie.type = INPUT_EVENT_QUIT;
                push_input_event(&ie);
                running = 0;
                break;
            case SDL_KEYDOWN:
                ie.type = INPUT_EVENT_KEY_DOWN;
                ie.keycode = e.key.keysym.scancode;
                push_input_event(&ie);
                break;
            case SDL_KEYUP:
                ie.type = INPUT_EVENT_KEY_UP;
                ie.keycode = e.key.keysym.scancode;
                push_input_event(&ie);
                break;
            case SDL_MOUSEMOTION:
                scale_mouse(e.motion.x, e.motion.y, &gx, &gy);
                ie.type = INPUT_EVENT_MOUSE_MOTION;
                ie.x = gx;
                ie.y = gy;
                push_input_event(&ie);
                break;
            case SDL_MOUSEBUTTONDOWN:
                scale_mouse(e.button.x, e.button.y, &gx, &gy);
                ie.type = INPUT_EVENT_MOUSE_BUTTON_DOWN;
                ie.x = gx;
                ie.y = gy;
                ie.button = e.button.button;
                push_input_event(&ie);
                break;
            case SDL_MOUSEBUTTONUP:
                scale_mouse(e.button.x, e.button.y, &gx, &gy);
                ie.type = INPUT_EVENT_MOUSE_BUTTON_UP;
                ie.x = gx;
                ie.y = gy;
                ie.button = e.button.button;
                push_input_event(&ie);
                break;
            case SDL_WINDOWEVENT:
                if (e.window.event == SDL_WINDOWEVENT_CLOSE)
                    running = 0;
                break;
        }
    }

    /* Update simulated accelerometer from keyboard state.
     * TouchPad held landscape: X = left/right tilt, Y = forward/back, Z = gravity.
     * At rest flat on table: (0, 0, -9.8).
     * Tilting left:  positive X.  Tilting right: negative X. */
    if (input_shm) {
        const Uint8 *keys = SDL_GetKeyboardState(NULL);
        float ax = 0.0f, ay = 0.0f, az = -9.8f;
        float tilt = 5.0f;  /* m/s² — moderate tilt */
        if (keys[SDL_SCANCODE_LEFT]  || keys[SDL_SCANCODE_A]) ax += tilt;
        if (keys[SDL_SCANCODE_RIGHT] || keys[SDL_SCANCODE_D]) ax -= tilt;
        if (keys[SDL_SCANCODE_UP]    || keys[SDL_SCANCODE_W]) ay += tilt;
        if (keys[SDL_SCANCODE_DOWN]  || keys[SDL_SCANCODE_S]) ay -= tilt;
        *input_shm_accel_x(input_shm) = ax;
        *input_shm_accel_y(input_shm) = ay;
        *input_shm_accel_z(input_shm) = az;
    }
}

/* --- Framebuffer Rendering (2D SDL games) --- */

static GLuint fb_texture = 0;
static uint8_t *fb_copy = NULL;
static uint32_t fb_copy_size = 0;

static void init_fb_rendering(void) {
    glGenTextures(1, &fb_texture);
    glBindTexture(GL_TEXTURE_2D, fb_texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
}

static void render_framebuffer(void) {
    if (!fb_shm) return;

    uint32_t *hdr = (uint32_t *)fb_shm;
    uint32_t w = hdr[0], h = hdr[1], pitch = hdr[2], bpp = hdr[3];
    uint32_t frame_ready = hdr[4];

    if (!frame_ready || w == 0 || h == 0) return;

    uint8_t *pixels = (uint8_t *)fb_shm + FB_HEADER_SIZE;
    uint32_t data_size = w * h * bpp;

    /* Copy pixels to local buffer so we don't modify SHM in-place */
    if (data_size > fb_copy_size) {
        free(fb_copy);
        fb_copy = malloc(data_size);
        fb_copy_size = data_size;
    }
    if (!fb_copy) return;
    memcpy(fb_copy, pixels, data_size);

    /* Clear frame_ready immediately after copying */
    hdr[4] = 0;

    /* Swap R and B in our local copy (SDL ARGB8888 = B,G,R,A bytes in memory) */
    if (bpp == 4) {
        for (uint32_t i = 0; i < data_size; i += 4) {
            uint8_t tmp = fb_copy[i];
            fb_copy[i] = fb_copy[i + 2];
            fb_copy[i + 2] = tmp;
        }
    }

    /* Upload framebuffer as texture */
    glBindTexture(GL_TEXTURE_2D, fb_texture);

    GLenum fmt = GL_RGBA;
    GLenum type = GL_UNSIGNED_BYTE;
    if (bpp == 2) {
        fmt = GL_RGB;
        type = GL_UNSIGNED_SHORT_5_6_5;
    } else if (bpp == 3) {
        fmt = GL_RGB;
    }

    glTexImage2D(GL_TEXTURE_2D, 0, fmt, w, h, 0, fmt, type, fb_copy);

    /* Draw fullscreen quad */
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0, 1, 1, 0, -1, 1);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();

    glEnable(GL_TEXTURE_2D);
    glColor4f(1, 1, 1, 1);

    glBegin(GL_QUADS);
    glTexCoord2f(0, 0); glVertex2f(0, 0);
    glTexCoord2f(1, 0); glVertex2f(1, 0);
    glTexCoord2f(1, 1); glVertex2f(1, 1);
    glTexCoord2f(0, 1); glVertex2f(0, 1);
    glEnd();

    glDisable(GL_TEXTURE_2D);
}

/* --- GL Command Replay (GLES games) --- */

/* Server-side vertex array state */
static struct {
    void *data;
    uint32_t size;
    uint32_t type;
    uint32_t stride;
    uint32_t count;
} srv_vertex = {0}, srv_texcoord = {0}, srv_color = {0}, srv_normal = {0};

/* --- Rotation: copy backbuffer, clear, draw rotated --- */

/* Set up a rotation FBO at the game's native portrait resolution.
 * The game renders into this FBO instead of the default framebuffer,
 * then rotation_present() blits it rotated to the actual window. */
static void rotation_init_fbo(int w, int h) {
    if (rot_fbo && rot_game_w == w && rot_game_h == h) return;
    /* Tear down old resources */
    if (rot_fbo) { pglDeleteFramebuffers(1, &rot_fbo); rot_fbo = 0; }
    if (rot_tex) { glDeleteTextures(1, &rot_tex); rot_tex = 0; }
    if (rot_depth_rbo) { pglDeleteRenderbuffers(1, &rot_depth_rbo); rot_depth_rbo = 0; }

    /* Color attachment */
    glGenTextures(1, &rot_tex);
    glBindTexture(GL_TEXTURE_2D, rot_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glBindTexture(GL_TEXTURE_2D, 0);

    /* Depth+Stencil attachment */
    pglGenRenderbuffers(1, &rot_depth_rbo);
    pglBindRenderbuffer(GL_RENDERBUFFER, rot_depth_rbo);
    pglRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
    pglBindRenderbuffer(GL_RENDERBUFFER, 0);

    /* FBO */
    pglGenFramebuffers(1, &rot_fbo);
    pglBindFramebuffer(GL_FRAMEBUFFER, rot_fbo);
    pglFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rot_tex, 0);
    pglFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rot_depth_rbo);

    GLenum status = pglCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        fprintf(stderr, "[SERVER] Rotation FBO incomplete: 0x%x\n", status);
    }
    /* Leave the rotation FBO bound — game will render into it */
    rot_game_w = w;
    rot_game_h = h;
    fprintf(stderr, "[SERVER] Rotation FBO ready: %dx%d (fbo=%u tex=%u)\n", w, h, rot_fbo, rot_tex);
}

/* Called after process_gl_commands(), before SwapWindow.
 * The game has rendered into rot_fbo. We now blit that texture
 * rotated onto the real window (FBO 0).
 * Uses glPushAttrib/glPopAttrib to fully save and restore GL state
 * so the game's state is preserved for the next frame. */
static void rotation_present(void) {
    /* Save ALL GL state */
    glPushAttrib(GL_ALL_ATTRIB_BITS);
    glPushClientAttrib(GL_CLIENT_ALL_ATTRIB_BITS);

    /* Save all three matrix stacks */
    glMatrixMode(GL_TEXTURE);
    glPushMatrix();
    glLoadIdentity();
    glMatrixMode(GL_PROJECTION);
    glPushMatrix();
    glLoadIdentity();
    glOrtho(-1, 1, -1, 1, -1, 1);
    glMatrixMode(GL_MODELVIEW);
    glPushMatrix();
    glLoadIdentity();

    /* Switch to the real window backbuffer */
    pglBindFramebuffer(GL_FRAMEBUFFER, 0);

    /* Set up clean state for our fullscreen quad */
    glViewport(0, 0, win_width, win_height);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_LIGHTING);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_ALPHA_TEST);
    glDisable(GL_FOG);
    glDisable(GL_STENCIL_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDepthMask(GL_FALSE);

    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);

    /* Rotate texture coordinates — vertices fill the screen,
     * texcoords select orientation */
    float verts[] = { -1,-1, 1,-1, 1,1, -1,1 };
    float texc[8];
    if (rotate_mode == 1) {         /* CW 90° */
        texc[0]=1; texc[1]=0;  texc[2]=1; texc[3]=1;
        texc[4]=0; texc[5]=1;  texc[6]=0; texc[7]=0;
    } else if (rotate_mode == 2) {  /* CCW 90° */
        texc[0]=0; texc[1]=1;  texc[2]=0; texc[3]=0;
        texc[4]=1; texc[5]=0;  texc[6]=1; texc[7]=1;
    } else if (rotate_mode == 3) {  /* 180° */
        texc[0]=1; texc[1]=1;  texc[2]=0; texc[3]=1;
        texc[4]=0; texc[5]=0;  texc[6]=1; texc[7]=0;
    } else {
        texc[0]=0; texc[1]=0;  texc[2]=1; texc[3]=0;
        texc[4]=1; texc[5]=1;  texc[6]=0; texc[7]=1;
    }

    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, rot_tex);
    glColor4f(1, 1, 1, 1);
    glEnableClientState(GL_VERTEX_ARRAY);
    glEnableClientState(GL_TEXTURE_COORD_ARRAY);
    glDisableClientState(GL_COLOR_ARRAY);
    glDisableClientState(GL_NORMAL_ARRAY);
    glVertexPointer(2, GL_FLOAT, 0, verts);
    glTexCoordPointer(2, GL_FLOAT, 0, texc);
    glDrawArrays(GL_TRIANGLE_FAN, 0, 4);

    /* Restore all three matrix stacks */
    glMatrixMode(GL_TEXTURE);
    glPopMatrix();
    glMatrixMode(GL_PROJECTION);
    glPopMatrix();
    glMatrixMode(GL_MODELVIEW);
    glPopMatrix();

    /* Restore ALL GL state */
    glPopClientAttrib();
    glPopAttrib();

    /* Re-bind the rotation FBO for the next frame's rendering */
    pglBindFramebuffer(GL_FRAMEBUFFER, rot_fbo);
}

/* --- GL command processing --- */

static void process_gl_commands(void *shm) {
    uint32_t write_pos = *gl_shm_write_pos(shm);
    void *data = gl_shm_data(shm);
    uint32_t pos = 0;

    while (pos < write_pos) {
        uint32_t *hdr = (uint32_t *)((char *)data + pos);
        uint32_t cmd_id = hdr[0];
        uint32_t total_size = hdr[1];
        void *payload = (char *)hdr + 8;
        uint32_t *p = (uint32_t *)payload;
        float *fp = (float *)payload;

        if (total_size < 8 || pos + total_size > GL_CMD_DATA_SIZE) break;

        switch (cmd_id) {
            /* State */
            case GL_CMD_ENABLE: glEnable(p[0]); break;
            case GL_CMD_DISABLE: glDisable(p[0]); break;
            case GL_CMD_BLEND_FUNC: glBlendFunc(p[0], p[1]); break;
            case GL_CMD_CLEAR_COLOR: glClearColor(fp[0], fp[1], fp[2], fp[3]); break;
            case GL_CMD_CLEAR: glClear(p[0]); break;
            case GL_CMD_VIEWPORT: glViewport((int)p[0], (int)p[1], (int)p[2], (int)p[3]); break;
            case GL_CMD_SCISSOR: glScissor((int)p[0], (int)p[1], (int)p[2], (int)p[3]); break;
            case GL_CMD_DEPTH_FUNC: glDepthFunc(p[0]); break;
            case GL_CMD_DEPTH_MASK: glDepthMask(p[0]); break;
            case GL_CMD_DEPTH_RANGEF: glDepthRange(fp[0], fp[1]); break;
            case GL_CMD_COLOR4F: glColor4f(fp[0], fp[1], fp[2], fp[3]); break;
            case GL_CMD_COLOR4UB: glColor4ub(p[0], p[1], p[2], p[3]); break;
            case GL_CMD_ALPHA_FUNC: glAlphaFunc(p[0], *(float*)&p[1]); break;
            case GL_CMD_SHADE_MODEL: glShadeModel(p[0]); break;
            case GL_CMD_LINE_WIDTH: glLineWidth(fp[0]); break;
            case GL_CMD_POINT_SIZE: glPointSize(fp[0]); break;
            case GL_CMD_FRONT_FACE: glFrontFace(p[0]); break;
            case GL_CMD_CULL_FACE: glCullFace(p[0]); break;
            case GL_CMD_HINT: glHint(p[0], p[1]); break;
            case GL_CMD_POLYGON_OFFSET: glPolygonOffset(fp[0], fp[1]); break;
            case GL_CMD_STENCIL_FUNC: glStencilFunc(p[0], p[1], p[2]); break;
            case GL_CMD_STENCIL_OP: glStencilOp(p[0], p[1], p[2]); break;
            case GL_CMD_STENCIL_MASK: glStencilMask(p[0]); break;
            case GL_CMD_COLOR_MASK: glColorMask(p[0], p[1], p[2], p[3]); break;
            case GL_CMD_TEX_ENVF: glTexEnvf(p[0], p[1], fp[2]); break;
            case GL_CMD_TEX_ENVI: glTexEnvi(p[0], p[1], p[2]); break;
            case GL_CMD_TEX_ENVFV: glTexEnvfv(p[0], p[1], fp + 2); break;
            case GL_CMD_PIXEL_STOREI: glPixelStorei(p[0], p[1]); break;

            case GL_CMD_GEN_TEXTURES: {
                uint32_t n = p[0];
                GLuint *arm_ids = p + 1;
                GLuint server_ids[64];
                if (n > 64) n = 64;
                glGenTextures(n, server_ids);
                for (uint32_t i = 0; i < n; i++) {
                    if (arm_ids[i] < MAX_GL_IDS)
                        tex_map[arm_ids[i]] = server_ids[i];
                }
                break;
            }
            case GL_CMD_DELETE_TEXTURES: {
                uint32_t n = p[0];
                GLuint server_ids[64];
                if (n > 64) n = 64;
                for (uint32_t i = 0; i < n; i++) {
                    GLuint arm_id = p[1 + i];
                    server_ids[i] = map_texture(arm_id);
                    if (arm_id < MAX_GL_IDS) tex_map[arm_id] = 0;
                }
                glDeleteTextures(n, server_ids);
                break;
            }
            case GL_CMD_BIND_TEXTURE: {
                static int bt_count = 0;
                GLuint srv_id = map_texture(p[1]);
                glBindTexture(p[0], srv_id);
                bt_count++;
                if (bt_count <= 100 || (bt_count % 500 == 0))
                    fprintf(stderr, "[SERVER] BindTexture arm=%u srv=%u (count=%d)\n", p[1], srv_id, bt_count);
                break;
            }
            case GL_CMD_TEX_IMAGE_2D: {
                GLenum target = p[0];
                GLint level = p[1];
                GLint ifmt = p[2];
                GLsizei w = p[3], h = p[4];
                GLenum fmt = p[5], type = p[6];
                uint32_t dsize = p[7];
                void *pix = dsize > 0 ? (p + 8) : NULL;
                static int texi_dbg = 0;
                if (texi_dbg < 30) {
                    fprintf(stderr, "[SERVER] TexImage2D: ifmt=0x%04X %dx%d fmt=0x%04X type=0x%04X dsize=%u px=%s\n",
                            ifmt, w, h, fmt, type, dsize, pix ? "yes" : "NULL");
                    texi_dbg++;
                }
                /* GLES uses unsized internal formats; desktop GL needs sized ones
                 * for certain types to avoid GL_INVALID_OPERATION */
                GLint gl_ifmt = ifmt;
                if (type == 0x8363 /* GL_UNSIGNED_SHORT_5_6_5 */) {
                    gl_ifmt = GL_RGB;
                } else if (type == 0x8033 /* GL_UNSIGNED_SHORT_4_4_4_4 */ ||
                           type == 0x8034 /* GL_UNSIGNED_SHORT_5_5_5_1 */) {
                    gl_ifmt = GL_RGBA;
                }
                glTexImage2D(target, level, gl_ifmt, w, h, 0, fmt, type, pix);
                break;
            }
            case GL_CMD_TEX_SUB_IMAGE_2D: {
                GLenum target = p[0];
                GLint level = p[1], xo = p[2], yo = p[3];
                GLsizei w = p[4], h = p[5];
                GLenum fmt = p[6], type = p[7];
                uint32_t dsize = p[8];
                void *pix = dsize > 0 ? (p + 9) : NULL;
                glTexSubImage2D(target, level, xo, yo, w, h, fmt, type, pix);
                break;
            }
            case GL_CMD_COMPRESSED_TEX_IMAGE_2D: {
                GLenum target = p[0];
                GLint level = p[1];
                GLenum ifmt = p[2];
                GLsizei w = p[3], h = p[4];
                GLsizei isize = p[5];
                void *d = (p + 6);

                static int tex_dbg = 0;
                if (tex_dbg < 50) {
                    fprintf(stderr, "[SERVER] CompressedTexImage2D: fmt=0x%04X %dx%d level=%d size=%d\n",
                            ifmt, w, h, level, isize);
                    tex_dbg++;
                }

                if (pvrtc_is_pvrtc(ifmt)) {
                    /* PVRTC: decompress to RGBA on CPU, upload uncompressed */
                    int out_size = 0;
                    uint8_t *rgba = pvrtc_decompress(ifmt, d, w, h, &out_size);
                    if (rgba) {
                        glTexImage2D(target, level, GL_RGBA, w, h, 0,
                                     GL_RGBA, GL_UNSIGNED_BYTE, rgba);
                        free(rgba);
                    } else {
                        fprintf(stderr, "[SERVER] PVRTC decompress FAILED: 0x%04X %dx%d\n", ifmt, w, h);
                    }
                } else if (atc_is_atc(ifmt)) {
                    /* ATC (Adreno): decompress to RGBA on CPU */
                    int out_size = 0;
                    uint8_t *rgba = atc_decompress(ifmt, d, w, h, &out_size);
                    if (rgba) {
                        glTexImage2D(target, level, GL_RGBA, w, h, 0,
                                     GL_RGBA, GL_UNSIGNED_BYTE, rgba);
                        GLenum aerr = glGetError();
                        if (aerr)
                            fprintf(stderr, "[SERVER] ATC upload GL error: 0x%04X fmt=0x%04X %dx%d lv=%d\n", aerr, ifmt, w, h, level);
                        else if (tex_dbg < 55) {
                            fprintf(stderr, "[SERVER] ATC decoded OK: fmt=0x%04X %dx%d lv=%d first4=[%02X %02X %02X %02X]\n",
                                    ifmt, w, h, level, rgba[0], rgba[1], rgba[2], rgba[3]);
                            if (level == 0 && tex_dbg < 5) {
                                const uint8_t *s = (const uint8_t *)d;
                                fprintf(stderr, "[SERVER] ATC src[0..15]: %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X\n",
                                        s[0],s[1],s[2],s[3],s[4],s[5],s[6],s[7],s[8],s[9],s[10],s[11],s[12],s[13],s[14],s[15]);
                                fprintf(stderr, "[SERVER] ATC out px0-3: (%02X,%02X,%02X,%02X) (%02X,%02X,%02X,%02X) (%02X,%02X,%02X,%02X) (%02X,%02X,%02X,%02X)\n",
                                        rgba[0],rgba[1],rgba[2],rgba[3], rgba[4],rgba[5],rgba[6],rgba[7],
                                        rgba[8],rgba[9],rgba[10],rgba[11], rgba[12],rgba[13],rgba[14],rgba[15]);
                            }
                        }
                        free(rgba);
                    } else {
                        fprintf(stderr, "[SERVER] ATC decompress FAILED: 0x%04X %dx%d\n", ifmt, w, h);
                    }
                } else {
                    /* ETC1/ETC2 or other compressed formats */
                    if (pglCompressedTexImage2D) {
                        /* Remap ETC1 (0x8D64) to ETC2 RGB8 (0x9274) —
                         * ETC1 data is a valid subset of ETC2, and desktop
                         * GPUs support ETC2 via GL_ARB_ES3_compatibility */
                        if (ifmt == 0x8D64) ifmt = 0x9274;
                        pglCompressedTexImage2D(target, level, ifmt, w, h, 0, isize, d);
                        GLenum err = glGetError();
                        if (err && tex_dbg < 60) {
                            fprintf(stderr, "[SERVER] CompressedTex GL error: 0x%04X for fmt=0x%04X\n", err, ifmt);
                        }
                    }
                }
                break;
            }
            case GL_CMD_TEX_PARAMETERF: glTexParameterf(p[0], p[1], fp[2]); break;
            case GL_CMD_TEX_PARAMETERI: glTexParameteri(p[0], p[1], p[2]); break;
            case GL_CMD_ACTIVE_TEXTURE:
                if (pglActiveTexture) pglActiveTexture(p[0]);
                break;
            case GL_CMD_CLIENT_ACTIVE_TEXTURE:
                glClientActiveTexture(p[0]);
                break;

            /* Matrices */
            case GL_CMD_MATRIX_MODE: glMatrixMode(p[0]); break;
            case GL_CMD_LOAD_IDENTITY: glLoadIdentity(); break;
            case GL_CMD_LOAD_MATRIXF: glLoadMatrixf(fp); break;
            case GL_CMD_MULT_MATRIXF: glMultMatrixf(fp); break;
            case GL_CMD_PUSH_MATRIX: glPushMatrix(); break;
            case GL_CMD_POP_MATRIX: glPopMatrix(); break;
            case GL_CMD_ORTHOF: glOrtho(fp[0], fp[1], fp[2], fp[3], fp[4], fp[5]); break;
            case GL_CMD_FRUSTUMF: glFrustum(fp[0], fp[1], fp[2], fp[3], fp[4], fp[5]); break;
            case GL_CMD_TRANSLATEF: glTranslatef(fp[0], fp[1], fp[2]); break;
            case GL_CMD_ROTATEF: glRotatef(fp[0], fp[1], fp[2], fp[3]); break;
            case GL_CMD_SCALEF: glScalef(fp[0], fp[1], fp[2]); break;

            /* Client state */
            case GL_CMD_ENABLE_CLIENT_STATE: glEnableClientState(p[0]); break;
            case GL_CMD_DISABLE_CLIENT_STATE: glDisableClientState(p[0]); break;

            /* Vertex data (inline from ARM) */
            case GL_CMD_VERTEX_POINTER: {
                /* [array_type] [size] [type] [stride] [count] [data...] */
                srv_vertex.size = p[1];
                srv_vertex.type = p[2];
                srv_vertex.stride = p[3];
                srv_vertex.count = p[4];
                srv_vertex.data = p + 5;
                glVertexPointer(p[1], p[2], p[3], p + 5);
                break;
            }
            case GL_CMD_TEX_COORD_POINTER: {
                srv_texcoord.size = p[1];
                srv_texcoord.type = p[2];
                srv_texcoord.stride = p[3];
                srv_texcoord.count = p[4];
                srv_texcoord.data = p + 5;
                glTexCoordPointer(p[1], p[2], p[3], p + 5);
                break;
            }
            case GL_CMD_COLOR_POINTER: {
                srv_color.size = p[1];
                srv_color.type = p[2];
                srv_color.stride = p[3];
                srv_color.count = p[4];
                srv_color.data = p + 5;
                glColorPointer(p[1], p[2], p[3], p + 5);
                break;
            }
            case GL_CMD_NORMAL_POINTER: {
                srv_normal.type = p[2];
                srv_normal.stride = p[3];
                srv_normal.count = p[4];
                srv_normal.data = p + 5;
                glNormalPointer(p[2], p[3], p + 5);
                break;
            }

            /* Draw */
            case GL_CMD_DRAW_ARRAYS:
                glDrawArrays(p[0], p[1], p[2]);
                break;
            case GL_CMD_DRAW_ELEMENTS: {
                GLenum mode = p[0];
                GLsizei count = p[1];
                GLenum type = p[2];
                uint32_t has_inline = p[3];
                void *indices = has_inline ? (p + 4) : NULL;
                glDrawElements(mode, count, type, indices);
                break;
            }

            /* FBO */
            case GL_CMD_GEN_FRAMEBUFFERS:
                if (pglGenFramebuffers) {
                    uint32_t n = p[0];
                    GLuint *arm_ids = p + 1;
                    GLuint sids[64];
                    if (n > 64) n = 64;
                    pglGenFramebuffers(n, sids);
                    for (uint32_t i = 0; i < n; i++)
                        if (arm_ids[i] < MAX_GL_IDS) fbo_map[arm_ids[i]] = sids[i];
                }
                break;
            case GL_CMD_DELETE_FRAMEBUFFERS:
                if (pglDeleteFramebuffers) {
                    uint32_t n = p[0];
                    GLuint sids[64];
                    if (n > 64) n = 64;
                    for (uint32_t i = 0; i < n; i++) {
                        GLuint a = p[1 + i];
                        sids[i] = map_framebuffer(a);
                        if (a < MAX_GL_IDS) fbo_map[a] = 0;
                    }
                    pglDeleteFramebuffers(n, sids);
                }
                break;
            case GL_CMD_BIND_FRAMEBUFFER:
                if (pglBindFramebuffer) {
                    GLuint fbo = map_framebuffer(p[1]);
                    /* When rotation is active, redirect FBO 0 to our rotation FBO
                     * so the game renders into a texture we can rotate later */
                    if (fbo == 0 && rotate_mode && rot_fbo)
                        fbo = rot_fbo;
                    pglBindFramebuffer(p[0], fbo);
                }
                break;
            case GL_CMD_FRAMEBUFFER_TEXTURE_2D:
                if (pglFramebufferTexture2D)
                    pglFramebufferTexture2D(p[0], p[1], p[2], map_texture(p[3]), p[4]);
                break;
            case GL_CMD_FRAMEBUFFER_RENDERBUFFER:
                if (pglFramebufferRenderbuffer)
                    pglFramebufferRenderbuffer(p[0], p[1], p[2], map_renderbuffer(p[3]));
                break;
            case GL_CMD_CHECK_FRAMEBUFFER_STATUS:
                if (pglCheckFramebufferStatus) pglCheckFramebufferStatus(p[0]);
                break;

            /* RBO */
            case GL_CMD_GEN_RENDERBUFFERS:
                if (pglGenRenderbuffers) {
                    uint32_t n = p[0];
                    GLuint *arm_ids = p + 1;
                    GLuint sids[64];
                    if (n > 64) n = 64;
                    pglGenRenderbuffers(n, sids);
                    for (uint32_t i = 0; i < n; i++)
                        if (arm_ids[i] < MAX_GL_IDS) rbo_map[arm_ids[i]] = sids[i];
                }
                break;
            case GL_CMD_DELETE_RENDERBUFFERS:
                if (pglDeleteRenderbuffers) {
                    uint32_t n = p[0];
                    GLuint sids[64];
                    if (n > 64) n = 64;
                    for (uint32_t i = 0; i < n; i++) {
                        GLuint a = p[1 + i];
                        sids[i] = map_renderbuffer(a);
                        if (a < MAX_GL_IDS) rbo_map[a] = 0;
                    }
                    pglDeleteRenderbuffers(n, sids);
                }
                break;
            case GL_CMD_BIND_RENDERBUFFER:
                if (pglBindRenderbuffer) pglBindRenderbuffer(p[0], map_renderbuffer(p[1]));
                break;
            case GL_CMD_RENDERBUFFER_STORAGE:
                if (pglRenderbufferStorage) pglRenderbufferStorage(p[0], p[1], p[2], p[3]);
                break;

            /* VBO */
            case GL_CMD_GEN_BUFFERS:
                if (pglGenBuffers) {
                    uint32_t n = p[0];
                    GLuint *arm_ids = p + 1;
                    GLuint sids[64];
                    if (n > 64) n = 64;
                    pglGenBuffers(n, sids);
                    for (uint32_t i = 0; i < n; i++)
                        if (arm_ids[i] < MAX_GL_IDS) vbo_map[arm_ids[i]] = sids[i];
                }
                break;
            case GL_CMD_DELETE_BUFFERS:
                if (pglDeleteBuffers) {
                    uint32_t n = p[0];
                    GLuint sids[64];
                    if (n > 64) n = 64;
                    for (uint32_t i = 0; i < n; i++) {
                        GLuint a = p[1 + i];
                        sids[i] = map_buffer(a);
                        if (a < MAX_GL_IDS) vbo_map[a] = 0;
                    }
                    pglDeleteBuffers(n, sids);
                }
                break;
            case GL_CMD_BIND_BUFFER:
                if (pglBindBuffer) pglBindBuffer(p[0], map_buffer(p[1]));
                break;
            case GL_CMD_BUFFER_DATA:
                if (pglBufferData) {
                    GLenum target = p[0];
                    GLsizei size = p[1];
                    GLenum usage = p[2];
                    void *d = (total_size > 8 + 12) ? (p + 3) : NULL;
                    pglBufferData(target, size, d, usage);
                }
                break;
            case GL_CMD_BUFFER_SUB_DATA:
                if (pglBufferSubData) {
                    GLenum target = p[0];
                    GLint offset = p[1];
                    GLsizei size = p[2];
                    pglBufferSubData(target, offset, size, p + 3);
                }
                break;

            /* Lighting */
            case GL_CMD_LIGHTF: glLightf(p[0], p[1], fp[2]); break;
            case GL_CMD_LIGHTFV: glLightfv(p[0], p[1], fp + 2); break;
            case GL_CMD_LIGHT_MODELF: glLightModelf(p[0], fp[1]); break;
            case GL_CMD_LIGHT_MODELFV: glLightModelfv(p[0], fp + 1); break;
            case GL_CMD_GET_LIGHTFV: break; /* handled ARM-side */
            case GL_CMD_MATERIALF: glMaterialf(p[0], p[1], fp[2]); break;
            case GL_CMD_MATERIALFV: glMaterialfv(p[0], p[1], fp + 2); break;

            /* Fog */
            case GL_CMD_FOGF: glFogf(p[0], fp[1]); break;
            case GL_CMD_FOGFV: glFogfv(p[0], fp + 1); break;
            case GL_CMD_FOGI: glFogi(p[0], p[1]); break;

            /* Additional state commands */
            case GL_CMD_CLEAR_DEPTHF: glClearDepth((double)fp[0]); break;
            case GL_CMD_CLEAR_STENCIL: glClearStencil((GLint)p[0]); break;
            case GL_CMD_NORMAL3F: glNormal3f(fp[0], fp[1], fp[2]); break;
            case GL_CMD_MULTI_TEX_COORD4F:
                glMultiTexCoord4f(p[0], fp[1], fp[2], fp[3], fp[4]);
                break;
            case GL_CMD_CLIP_PLANEF: {
                double eq[4] = { fp[1], fp[2], fp[3], fp[4] };
                glClipPlane(p[0], eq);
                break;
            }
            case GL_CMD_POINT_PARAMETERF: glPointParameterf(p[0], fp[1]); break;
            case GL_CMD_POINT_PARAMETERFV: glPointParameterfv(p[0], fp + 1); break;
            case GL_CMD_SAMPLE_COVERAGE: glSampleCoverage(fp[0], (GLboolean)p[1]); break;
            case GL_CMD_LOGIC_OP: glLogicOp(p[0]); break;
            case GL_CMD_TEX_ENVIV: glTexEnviv(p[0], p[1], (const GLint *)(p + 2)); break;
            case GL_CMD_TEX_PARAMETERFV: glTexParameterfv(p[0], p[1], fp + 2); break;
            case GL_CMD_TEX_PARAMETERIV: glTexParameteriv(p[0], p[1], (const GLint *)(p + 2)); break;
            case GL_CMD_COMPRESSED_TEX_SUB_IMAGE_2D: {
                GLsizei imgSize = p[7];
                if (pglCompressedTexSubImage2D)
                    pglCompressedTexSubImage2D(p[0], p[1], p[2], p[3], p[4], p[5], p[6],
                                                imgSize, (char *)payload + 32);
                break;
            }
            case GL_CMD_COPY_TEX_IMAGE_2D:
                glCopyTexImage2D(p[0], p[1], p[2], p[3], p[4], p[5], p[6], 0);
                break;
            case GL_CMD_COPY_TEX_SUB_IMAGE_2D:
                glCopyTexSubImage2D(p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7]);
                break;
            case GL_CMD_GENERATE_MIPMAP:
                if (pglGenerateMipmap) pglGenerateMipmap(p[0]);
                break;
            case GL_CMD_BLEND_FUNC_SEPARATE:
                if (pglBlendFuncSeparate) pglBlendFuncSeparate(p[0], p[1], p[2], p[3]);
                break;
            case GL_CMD_BLEND_EQUATION:
                if (pglBlendEquation) pglBlendEquation(p[0]);
                break;
            case GL_CMD_BLEND_EQUATION_SEPARATE:
                if (pglBlendEquationSeparate) pglBlendEquationSeparate(p[0], p[1]);
                break;

            /* Misc */
            case GL_CMD_FLUSH: glFlush(); break;
            case GL_CMD_FINISH: glFinish(); break;
            case GL_CMD_SWAP_BUFFERS:
                /* This shouldn't appear mid-stream — handled by frame_ready */
                break;

            default:
                fprintf(stderr, "[SERVER] Unknown GL cmd: %u (size %u)\n", cmd_id, total_size);
                break;
        }

        /* Check for GL errors after every command (first 200 errors only) */
        {
            static int gl_err_count = 0;
            GLenum err = glGetError();
            if (err && gl_err_count < 200) {
                fprintf(stderr, "[SERVER] GL error 0x%x after cmd %u (size %u)\n",
                        err, cmd_id, total_size);
                gl_err_count++;
            }
        }

        pos += total_size;
    }
}

/* --- Signal Handler --- */

static void sigint_handler(int sig) {
    (void)sig;
    running = 0;
}

/* --- Main --- */

int main(int argc, char *argv[]) {
    (void)argc; (void)argv;

    signal(SIGINT, sigint_handler);
    signal(SIGTERM, sigint_handler);

    /* Parse optional window size from args */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-w") == 0 && i + 1 < argc) win_width = atoi(argv[++i]);
        else if (strcmp(argv[i], "-h") == 0 && i + 1 < argc) win_height = atoi(argv[++i]);
        else if (strcmp(argv[i], "-gl") == 0) use_gl_relay = 1;
        else if (strcmp(argv[i], "-rotate") == 0 && i + 1 < argc) {
            i++;
            if (strcmp(argv[i], "CW") == 0 || strcmp(argv[i], "cw") == 0) rotate_mode = 1;
            else if (strcmp(argv[i], "CCW") == 0 || strcmp(argv[i], "ccw") == 0) rotate_mode = 2;
            else if (strcmp(argv[i], "180") == 0) rotate_mode = 3;
        }
    }

    /* For 90°/270° rotation the game renders at portrait resolution
     * (e.g. 768x1024) but the window stays landscape (1024x768).
     * We capture the game's portrait backbuffer and blit it rotated. */

    fprintf(stderr, "[SERVER] Starting display server (%dx%d, gl=%s, rotate=%s)\n",
            win_width, win_height, use_gl_relay ? "forced" : "auto",
            rotate_mode == 0 ? "none" : rotate_mode == 1 ? "CW" :
            rotate_mode == 2 ? "CCW" : "180");

    /* Initialize SDL */
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO) < 0) {
        fprintf(stderr, "[SERVER] SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }

    /* Create window with OpenGL */
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);

    window = SDL_CreateWindow("webOS PDK Runner",
                              SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                              win_width, win_height,
                              SDL_WINDOW_OPENGL | SDL_WINDOW_SHOWN);
    if (!window) {
        fprintf(stderr, "[SERVER] SDL_CreateWindow failed: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }

    gl_context = SDL_GL_CreateContext(window);
    if (!gl_context) {
        fprintf(stderr, "[SERVER] SDL_GL_CreateContext failed: %s\n", SDL_GetError());
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }

    SDL_GL_SetSwapInterval(1); /* vsync */
    load_gl_extensions();

    fprintf(stderr, "[SERVER] OpenGL: %s / %s\n", glGetString(GL_VENDOR), glGetString(GL_RENDERER));

    /* Setup initial GL state */
    glViewport(0, 0, win_width, win_height);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    SDL_GL_SwapWindow(window);

    /* Create SHM regions */
    fb_shm = create_shm(FB_SHM_NAME, FB_SHM_SIZE);
    gl_cmd_shm = create_shm(GL_SHM_NAME, GL_SHM_SIZE);
    input_shm = create_shm(INPUT_SHM_NAME, INPUT_SHM_SIZE);
    audio_shm = create_shm(AUDIO_SHM_NAME, AUDIO_SHM_SIZE);

    if (!fb_shm || !gl_cmd_shm || !input_shm || !audio_shm) {
        fprintf(stderr, "[SERVER] Failed to create SHM\n");
        cleanup_shm();
        SDL_GL_DeleteContext(gl_context);
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }

    /* Set screen size in input SHM */
    *input_shm_screen_w(input_shm) = win_width;
    *input_shm_screen_h(input_shm) = win_height;

    /* Open audio at default rate; will reopen at game's rate once known */
    {
        SDL_AudioSpec want, have;
        SDL_zero(want);
        want.freq = 44100;
        want.format = AUDIO_S16LSB;
        want.channels = 2;
        want.samples = 1024;
        want.callback = audio_callback;
        audio_dev = SDL_OpenAudioDevice(NULL, 0, &want, &have,
                                        SDL_AUDIO_ALLOW_ANY_CHANGE);
        if (audio_dev > 0) {
            SDL_PauseAudioDevice(audio_dev, 0);
            fprintf(stderr, "[SERVER] Audio: %dHz, %dch (initial)\n",
                    have.freq, have.channels);
            audio_opened = 1;
        }
    }

    init_fb_rendering();

    /* Set up rotation FBO before the main loop — needed for both
     * forced GL mode (-gl) and auto-detected GL mode */
    if (rotate_mode && pglGenFramebuffers) {
        int game_w, game_h;
        if (rotate_mode == 1 || rotate_mode == 2) {
            /* CW/CCW: game renders portrait (swapped from window) */
            game_w = win_height;  /* 768 */
            game_h = win_width;   /* 1024 */
        } else {
            /* 180°: same resolution as window */
            game_w = win_width;
            game_h = win_height;
        }
        rotation_init_fbo(game_w, game_h);
        /* FBO is left bound — game will render into it */
    }

    fprintf(stderr, "[SERVER] Ready. Waiting for game...\n");

    /* Main loop */
    while (running) {
        handle_sdl_events();

        /* Auto-detect GL mode: if GL commands arrive, switch permanently */
        if (!use_gl_relay &&
            (*gl_shm_frame_ready(gl_cmd_shm) || *gl_shm_flush_request(gl_cmd_shm))) {
            use_gl_relay = 1;
            fprintf(stderr, "[SERVER] GL commands detected — switching to GL relay mode\n");
            /* Reset GL state left over from framebuffer rendering.
             * Only undo what init_fb_rendering/render_framebuffer changed.
             * Don't enable things like GL_DEPTH_TEST — let the game control that. */
            glBindTexture(GL_TEXTURE_2D, 0);
            glDisable(GL_TEXTURE_2D);
            glDisable(GL_BLEND);
            glMatrixMode(GL_PROJECTION);
            glLoadIdentity();
            glMatrixMode(GL_MODELVIEW);
            glLoadIdentity();
            glViewport(0, 0, win_width, win_height);
            glClearColor(0, 0, 0, 1);
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);

            /* If rotation FBO exists (created before main loop), bind it
             * so auto-detected GL games also render into it */
            if (rotate_mode && rot_fbo)
                pglBindFramebuffer(GL_FRAMEBUFFER, rot_fbo);
        }

        if (use_gl_relay) {
            /* Check for mid-frame flush */
            if (*gl_shm_flush_request(gl_cmd_shm)) {
                process_gl_commands(gl_cmd_shm);
                *gl_shm_write_pos(gl_cmd_shm) = 0;
                __sync_synchronize();
                *gl_shm_flush_request(gl_cmd_shm) = 0;
            }

            /* Check for complete frame */
            if (*gl_shm_frame_ready(gl_cmd_shm)) {
                process_gl_commands(gl_cmd_shm);
                /* If rotation active, blit rotation FBO to window, rotated */
                if (rotate_mode && rot_fbo) {
                    rotation_present();
                }
                SDL_GL_SwapWindow(window);
                *gl_shm_write_pos(gl_cmd_shm) = 0;
                __sync_synchronize();
                *gl_shm_frame_ready(gl_cmd_shm) = 0;
            }
        } else {
            /* Framebuffer mode */
            static int frame_count = 0;
            uint32_t *fb_hdr = (uint32_t *)fb_shm;
            if (fb_hdr[4]) { /* frame_ready */
                if (frame_count == 0)
                    fprintf(stderr, "[SERVER] First frame: %ux%u bpp=%u\n",
                            fb_hdr[0], fb_hdr[1], fb_hdr[3]);
                frame_count++;
                glClear(GL_COLOR_BUFFER_BIT);
                render_framebuffer();
                SDL_GL_SwapWindow(window);
            }
        }

        /* Reopen audio at game's actual sample rate if it differs */
        if (audio_shm && audio_opened == 1) {
            uint32_t *ahdr = (uint32_t *)audio_shm;
            if (ahdr[6] /* active */ && ahdr[0] > 0) {
                uint32_t game_freq = ahdr[0];
                uint32_t game_ch = ahdr[1];
                uint32_t game_fmt = ahdr[2];
                fprintf(stderr, "[SERVER] Game audio: %uHz, %uch, fmt=0x%x\n",
                        game_freq, game_ch, game_fmt);

                /* Close current device and reopen at game's rate */
                if (audio_dev > 0) {
                    SDL_CloseAudioDevice(audio_dev);
                    audio_dev = 0;
                }

                /* Reset ring buffer so we don't play stale data */
                ahdr[4] = ahdr[3]; /* read_pos = write_pos */
                __sync_synchronize();

                SDL_AudioSpec want, have;
                SDL_zero(want);
                want.freq = game_freq;
                want.format = game_fmt ? game_fmt : AUDIO_S16LSB;
                want.channels = game_ch ? game_ch : 2;
                want.samples = 1024;
                want.callback = audio_callback;

                audio_dev = SDL_OpenAudioDevice(NULL, 0, &want, &have,
                                                SDL_AUDIO_ALLOW_FORMAT_CHANGE |
                                                SDL_AUDIO_ALLOW_CHANNELS_CHANGE);
                if (audio_dev > 0) {
                    SDL_PauseAudioDevice(audio_dev, 0);
                    fprintf(stderr, "[SERVER] Audio reopened: %dHz, %dch\n",
                            have.freq, have.channels);
                } else {
                    fprintf(stderr, "[SERVER] Audio reopen failed: %s\n", SDL_GetError());
                }
                audio_opened = 2; /* done, don't check again */
            }
        }

        /* Small sleep to avoid burning CPU when idle */
        if (!use_gl_relay || !*gl_shm_arm_waiting(gl_cmd_shm)) {
            SDL_Delay(1);
        }
    }

    fprintf(stderr, "[SERVER] Shutting down...\n");
    if (audio_dev > 0) SDL_CloseAudioDevice(audio_dev);
    cleanup_shm();
    SDL_GL_DeleteContext(gl_context);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
