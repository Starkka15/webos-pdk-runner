/*
 * gles_relay.c — ARM-side GLES 1.1 command serializer
 * Intercepts OpenGL ES 1.1 calls from the game and serializes them
 * into a shared memory command buffer for the display server to replay.
 *
 * Built as libGLES_CM.so (ARM shared library).
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <dlfcn.h>
#include <sched.h>

#include "pdk_gl_cmd.h"

/* Debug tracing */
#define GLTRACE(...) fprintf(stderr, "[GLES] " __VA_ARGS__)

/* GL types for GLES 1.1 */
typedef unsigned int GLenum;
typedef unsigned int GLbitfield;
typedef unsigned int GLuint;
typedef int GLint;
typedef int GLsizei;
typedef float GLfloat;
typedef float GLclampf;
typedef unsigned char GLubyte;
typedef unsigned char GLboolean;
typedef void GLvoid;
typedef int GLfixed;

/* GL constants we need */
#define GL_FLOAT                 0x1406
#define GL_UNSIGNED_BYTE         0x1401
#define GL_UNSIGNED_SHORT        0x1403
#define GL_BYTE                  0x1400
#define GL_SHORT                 0x1402
#define GL_FIXED                 0x140C
#define GL_POINTS                0x0000
#define GL_LINES                 0x0001
#define GL_LINE_LOOP             0x0002
#define GL_LINE_STRIP            0x0003
#define GL_TRIANGLES             0x0004
#define GL_TRIANGLE_STRIP        0x0005
#define GL_TRIANGLE_FAN          0x0006
#define GL_VERTEX_ARRAY          0x8074
#define GL_TEXTURE_COORD_ARRAY   0x8078
#define GL_COLOR_ARRAY           0x8076
#define GL_NORMAL_ARRAY          0x8075
#define GL_ARRAY_BUFFER          0x8892
#define GL_ELEMENT_ARRAY_BUFFER  0x8893

/* Shared memory pointer */
static void *gl_shm = NULL;

/* Max texture units for multi-texture tracking */
#define MAX_TEX_UNITS 4

/* Client-side array tracking */
static struct {
    const void *pointer;
    GLint size;
    GLenum type;
    GLsizei stride;
    GLboolean enabled;
} vertex_array = {0}, texcoord_array[MAX_TEX_UNITS] = {{0}}, color_array = {0}, normal_array = {0};

/* Which client texture unit is active (0 = GL_TEXTURE0, etc.) */
static int active_client_tex_unit = 0;

/* VBO tracking */
static GLuint current_array_buffer = 0;
static GLuint current_element_buffer = 0;

static void init_shm(void) {
    if (gl_shm) return;

    int fd = shm_open(GL_SHM_NAME, O_RDWR, 0666);
    if (fd < 0) {
        /* Server hasn't created it yet — create it ourselves and wait */
        fd = shm_open(GL_SHM_NAME, O_CREAT | O_RDWR, 0666);
        if (fd < 0) {
            perror("[GLES] shm_open failed");
            exit(1);
        }
        if (ftruncate(fd, GL_SHM_SIZE) < 0) {
            perror("[GLES] ftruncate failed");
            exit(1);
        }
    }

    gl_shm = mmap(NULL, GL_SHM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (gl_shm == MAP_FAILED) {
        perror("[GLES] mmap failed");
        exit(1);
    }

    /* Initialize */
    *gl_shm_write_pos(gl_shm) = 0;
    *gl_shm_frame_ready(gl_shm) = 0;
    *gl_shm_server_ack(gl_shm) = 0;
    *gl_shm_flush_request(gl_shm) = 0;
    *gl_shm_arm_waiting(gl_shm) = 0;

    fprintf(stderr, "[GLES] SHM initialized (%d MB)\n", GL_SHM_SIZE / (1024*1024));
}

/* Write a command to the SHM buffer */
static void *begin_cmd(uint32_t cmd_id, uint32_t payload_size) {
    if (!gl_shm) init_shm();

    uint32_t total = (8 + payload_size + 3) & ~3u;  /* cmd_id + total_size + payload, 4-byte aligned */
    uint32_t pos = *gl_shm_write_pos(gl_shm);

    if (pos + total > GL_CMD_DATA_SIZE) {
        fprintf(stderr, "[GLES] BUFFER OVERFLOW! pos=%u total=%u max=%u cmd=%u\n",
                pos, total, (uint32_t)GL_CMD_DATA_SIZE, cmd_id);
    }

    /* Check if we need to flush mid-frame */
    if (pos + total > GL_CMD_DATA_SIZE - 256) {
        /* Signal mid-frame flush */
        *gl_shm_flush_request(gl_shm) = 1;
        *gl_shm_arm_waiting(gl_shm) = 1;
        __sync_synchronize();

        /* Wait for server to process */
        while (*gl_shm_flush_request(gl_shm)) {
            sched_yield();
        }
        *gl_shm_arm_waiting(gl_shm) = 0;
        pos = 0;
        *gl_shm_write_pos(gl_shm) = 0;
    }

    void *data = (char *)gl_shm_data(gl_shm) + pos;
    uint32_t *hdr = (uint32_t *)data;
    hdr[0] = cmd_id;
    hdr[1] = total;

    *gl_shm_write_pos(gl_shm) = pos + total;

    return (char *)data + 8;  /* return pointer to payload */
}

static void signal_frame(void) {
    __sync_synchronize();
    *gl_shm_frame_ready(gl_shm) = 1;
    *gl_shm_arm_waiting(gl_shm) = 1;
    __sync_synchronize();

    /* Wait for server to process frame */
    while (*gl_shm_frame_ready(gl_shm)) {
        sched_yield();
    }
    *gl_shm_arm_waiting(gl_shm) = 0;
    *gl_shm_write_pos(gl_shm) = 0;
}

/* Helper: compute bytes per vertex component */
static int type_size(GLenum type) {
    switch (type) {
        case GL_BYTE: case GL_UNSIGNED_BYTE: return 1;
        case GL_SHORT: case GL_UNSIGNED_SHORT: return 2;
        case GL_FLOAT: case GL_FIXED: return 4;
        default: return 4;
    }
}

static int compute_stride(GLint size, GLenum type, GLsizei stride) {
    if (stride > 0) return stride;
    return size * type_size(type);
}

/* Fixed-point to float conversion (GLES 1.1 fixed = 16.16 format) */
static inline GLfloat x_to_f(GLfixed x) { return (GLfloat)x / 65536.0f; }
static inline GLclampf x_to_cf(GLfixed x) {
    GLfloat f = (GLfloat)x / 65536.0f;
    return f < 0.0f ? 0.0f : (f > 1.0f ? 1.0f : f);
}

/* ======================================================================
 * GLES 1.1 API Implementation
 * ====================================================================== */

/* --- State --- */

void glEnable(GLenum cap) {
    GLTRACE("glEnable(0x%x)\n", cap);
    uint32_t *p = begin_cmd(GL_CMD_ENABLE, 4);
    p[0] = cap;
}

void glDisable(GLenum cap) {
    GLTRACE("glDisable(0x%x)\n", cap);
    uint32_t *p = begin_cmd(GL_CMD_DISABLE, 4);
    p[0] = cap;
}

void glBlendFunc(GLenum sfactor, GLenum dfactor) {
    GLTRACE("glBlendFunc(0x%x, 0x%x)\n", sfactor, dfactor);
    uint32_t *p = begin_cmd(GL_CMD_BLEND_FUNC, 8);
    p[0] = sfactor;
    p[1] = dfactor;
}

void glClearColor(GLclampf r, GLclampf g, GLclampf b, GLclampf a) {
    GLTRACE("glClearColor(%f,%f,%f,%f)\n", r, g, b, a);
    float *p = begin_cmd(GL_CMD_CLEAR_COLOR, 16);
    p[0] = r; p[1] = g; p[2] = b; p[3] = a;
}

void glClear(GLbitfield mask) {
    GLTRACE("glClear(0x%x)\n", mask);
    uint32_t *p = begin_cmd(GL_CMD_CLEAR, 4);
    p[0] = mask;
}

void glViewport(GLint x, GLint y, GLsizei w, GLsizei h) {
    GLTRACE("glViewport(%d,%d,%d,%d)\n", x, y, w, h);
    int32_t *p = begin_cmd(GL_CMD_VIEWPORT, 16);
    p[0] = x; p[1] = y; p[2] = w; p[3] = h;
}

void glScissor(GLint x, GLint y, GLsizei w, GLsizei h) {
    GLTRACE("glScissor(%d,%d,%d,%d)\n", x, y, w, h);
    int32_t *p = begin_cmd(GL_CMD_SCISSOR, 16);
    p[0] = x; p[1] = y; p[2] = w; p[3] = h;
}

void glDepthFunc(GLenum func) {
    uint32_t *p = begin_cmd(GL_CMD_DEPTH_FUNC, 4);
    p[0] = func;
}

void glDepthMask(GLboolean flag) {
    uint32_t *p = begin_cmd(GL_CMD_DEPTH_MASK, 4);
    p[0] = flag;
}

void glDepthRangef(GLclampf near, GLclampf far) {
    float *p = begin_cmd(GL_CMD_DEPTH_RANGEF, 8);
    p[0] = near; p[1] = far;
}

void glColor4f(GLfloat r, GLfloat g, GLfloat b, GLfloat a) {
    GLTRACE("glColor4f(%f,%f,%f,%f)\n", r, g, b, a);
    float *p = begin_cmd(GL_CMD_COLOR4F, 16);
    p[0] = r; p[1] = g; p[2] = b; p[3] = a;
}

void glColor4ub(GLubyte r, GLubyte g, GLubyte b, GLubyte a) {
    uint32_t *p = begin_cmd(GL_CMD_COLOR4UB, 16);
    p[0] = r; p[1] = g; p[2] = b; p[3] = a;
}

void glAlphaFunc(GLenum func, GLclampf ref) {
    void *p = begin_cmd(GL_CMD_ALPHA_FUNC, 8);
    *(uint32_t *)p = func;
    *(float *)((char *)p + 4) = ref;
}

void glShadeModel(GLenum mode) {
    uint32_t *p = begin_cmd(GL_CMD_SHADE_MODEL, 4);
    p[0] = mode;
}

void glLineWidth(GLfloat width) {
    float *p = begin_cmd(GL_CMD_LINE_WIDTH, 4);
    p[0] = width;
}

void glPointSize(GLfloat size) {
    float *p = begin_cmd(GL_CMD_POINT_SIZE, 4);
    p[0] = size;
}

void glPointSizePointerOES(GLenum type, GLsizei stride, const GLvoid *pointer) {
    /* Point sprite size array — stub for now */
    (void)type; (void)stride; (void)pointer;
    GLTRACE("glPointSizePointerOES [stub]\n");
}

void glFrontFace(GLenum mode) {
    uint32_t *p = begin_cmd(GL_CMD_FRONT_FACE, 4);
    p[0] = mode;
}

void glCullFace(GLenum mode) {
    uint32_t *p = begin_cmd(GL_CMD_CULL_FACE, 4);
    p[0] = mode;
}

void glHint(GLenum target, GLenum mode) {
    uint32_t *p = begin_cmd(GL_CMD_HINT, 8);
    p[0] = target; p[1] = mode;
}

void glPolygonOffset(GLfloat factor, GLfloat units) {
    float *p = begin_cmd(GL_CMD_POLYGON_OFFSET, 8);
    p[0] = factor; p[1] = units;
}

void glStencilFunc(GLenum func, GLint ref, GLuint mask) {
    uint32_t *p = begin_cmd(GL_CMD_STENCIL_FUNC, 12);
    p[0] = func; p[1] = (uint32_t)ref; p[2] = mask;
}

void glStencilOp(GLenum sfail, GLenum dpfail, GLenum dppass) {
    uint32_t *p = begin_cmd(GL_CMD_STENCIL_OP, 12);
    p[0] = sfail; p[1] = dpfail; p[2] = dppass;
}

void glStencilMask(GLuint mask) {
    uint32_t *p = begin_cmd(GL_CMD_STENCIL_MASK, 4);
    p[0] = mask;
}

void glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a) {
    uint32_t *p = begin_cmd(GL_CMD_COLOR_MASK, 16);
    p[0] = r; p[1] = g; p[2] = b; p[3] = a;
}

void glTexEnvf(GLenum target, GLenum pname, GLfloat param) {
    void *p = begin_cmd(GL_CMD_TEX_ENVF, 12);
    ((uint32_t *)p)[0] = target;
    ((uint32_t *)p)[1] = pname;
    ((float *)((char *)p + 8))[0] = param;
}

void glTexEnvi(GLenum target, GLenum pname, GLint param) {
    uint32_t *p = begin_cmd(GL_CMD_TEX_ENVI, 12);
    p[0] = target; p[1] = pname; p[2] = (uint32_t)param;
}

void glTexEnvfv(GLenum target, GLenum pname, const GLfloat *params) {
    void *p = begin_cmd(GL_CMD_TEX_ENVFV, 8 + 16);
    ((uint32_t *)p)[0] = target;
    ((uint32_t *)p)[1] = pname;
    memcpy((char *)p + 8, params, 16);
}

void glPixelStorei(GLenum pname, GLint param) {
    uint32_t *p = begin_cmd(GL_CMD_PIXEL_STOREI, 8);
    p[0] = pname; p[1] = (uint32_t)param;
}

/* --- Textures --- */

void glGenTextures(GLsizei n, GLuint *textures) {
    GLTRACE("glGenTextures(%d)\n", n);
    /* We need the server to generate IDs and return them.
     * For simplicity, we generate sequential IDs locally.
     * The server will use the same IDs since we control both sides. */
    static GLuint next_tex = 1;
    for (int i = 0; i < n; i++) {
        textures[i] = next_tex++;
    }
    uint32_t *p = begin_cmd(GL_CMD_GEN_TEXTURES, 4 + n * 4);
    p[0] = n;
    memcpy(p + 1, textures, n * 4);
}

void glDeleteTextures(GLsizei n, const GLuint *textures) {
    uint32_t *p = begin_cmd(GL_CMD_DELETE_TEXTURES, 4 + n * 4);
    p[0] = n;
    memcpy(p + 1, textures, n * 4);
}

void glBindTexture(GLenum target, GLuint texture) {
    GLTRACE("glBindTexture(0x%x, %u)\n", target, texture);
    uint32_t *p = begin_cmd(GL_CMD_BIND_TEXTURE, 8);
    p[0] = target; p[1] = texture;
}

void glTexImage2D(GLenum target, GLint level, GLint internalformat,
                  GLsizei width, GLsizei height, GLint border,
                  GLenum format, GLenum type, const GLvoid *pixels) {
    GLTRACE("glTexImage2D(0x%x, %d, 0x%x, %dx%d, fmt=0x%x, type=0x%x, px=%p)\n",
            target, level, internalformat, width, height, format, type, pixels);

    /* Compute pixel data size */
    int bpp = 4; /* default RGBA */
    int components = 4;
    switch (format) {
        case 0x1906: components = 1; break; /* GL_ALPHA */
        case 0x1909: components = 1; break; /* GL_LUMINANCE */
        case 0x190A: components = 2; break; /* GL_LUMINANCE_ALPHA */
        case 0x1907: components = 3; break; /* GL_RGB */
        case 0x1908: components = 4; break; /* GL_RGBA */
    }
    int comp_size = 1;
    switch (type) {
        case GL_UNSIGNED_BYTE: comp_size = 1; break;
        case GL_UNSIGNED_SHORT: comp_size = 2; break;
        case 0x8033: bpp = 2; components = 1; comp_size = 1; break; /* GL_UNSIGNED_SHORT_4_4_4_4 */
        case 0x8034: bpp = 2; components = 1; comp_size = 1; break; /* GL_UNSIGNED_SHORT_5_5_5_1 */
        case 0x8363: bpp = 2; components = 1; comp_size = 1; break; /* GL_UNSIGNED_SHORT_5_6_5 */
        case GL_FLOAT: comp_size = 4; break;
    }
    if (type == 0x8033 || type == 0x8034 || type == 0x8363) {
        bpp = 2;
    } else {
        bpp = components * comp_size;
    }

    uint32_t data_size = pixels ? (width * height * bpp) : 0;
    uint32_t hdr_size = 28; /* 7 uint32s */

    uint32_t *p = begin_cmd(GL_CMD_TEX_IMAGE_2D, hdr_size + 4 + data_size);
    p[0] = target;
    p[1] = level;
    p[2] = internalformat;
    p[3] = width;
    p[4] = height;
    p[5] = format;
    p[6] = type;
    /* data_size at p[7], then pixel data */
    p[7] = data_size;
    if (data_size > 0 && pixels) {
        memcpy(p + 8, pixels, data_size);
    }
}

void glTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset,
                     GLsizei width, GLsizei height, GLenum format, GLenum type,
                     const GLvoid *pixels) {
    GLTRACE("glTexSubImage2D(0x%x, %d, %d,%d, %dx%d, fmt=0x%x, type=0x%x)\n",
            target, level, xoffset, yoffset, width, height, format, type);

    int bpp = 4;
    int components = 4;
    switch (format) {
        case 0x1906: components = 1; break;
        case 0x1909: components = 1; break;
        case 0x190A: components = 2; break;
        case 0x1907: components = 3; break;
        case 0x1908: components = 4; break;
    }
    int comp_size = 1;
    switch (type) {
        case GL_UNSIGNED_BYTE: comp_size = 1; break;
        case GL_UNSIGNED_SHORT: comp_size = 2; break;
        case 0x8033: case 0x8034: case 0x8363: bpp = 2; break;
        case GL_FLOAT: comp_size = 4; break;
    }
    if (type != 0x8033 && type != 0x8034 && type != 0x8363) {
        bpp = components * comp_size;
    }

    uint32_t data_size = pixels ? (width * height * bpp) : 0;
    uint32_t hdr_size = 32; /* 8 uint32s */

    uint32_t *p = begin_cmd(GL_CMD_TEX_SUB_IMAGE_2D, hdr_size + 4 + data_size);
    p[0] = target;
    p[1] = level;
    p[2] = xoffset;
    p[3] = yoffset;
    p[4] = width;
    p[5] = height;
    p[6] = format;
    p[7] = type;
    p[8] = data_size;
    if (data_size > 0 && pixels) {
        memcpy(p + 9, pixels, data_size);
    }
}

void glCompressedTexImage2D(GLenum target, GLint level, GLenum internalformat,
                             GLsizei width, GLsizei height, GLint border,
                             GLsizei imageSize, const GLvoid *data) {
    GLTRACE("glCompressedTexImage2D(0x%x, %d, 0x%x, %dx%d, size=%d)\n",
            target, level, internalformat, width, height, imageSize);
    uint32_t *p = begin_cmd(GL_CMD_COMPRESSED_TEX_IMAGE_2D, 24 + imageSize);
    p[0] = target;
    p[1] = level;
    p[2] = internalformat;
    p[3] = width;
    p[4] = height;
    p[5] = imageSize;
    if (imageSize > 0 && data) {
        memcpy(p + 6, data, imageSize);
    }
}

void glTexParameterf(GLenum target, GLenum pname, GLfloat param) {
    void *p = begin_cmd(GL_CMD_TEX_PARAMETERF, 12);
    ((uint32_t *)p)[0] = target;
    ((uint32_t *)p)[1] = pname;
    ((float *)((char *)p + 8))[0] = param;
}

void glTexParameteri(GLenum target, GLenum pname, GLint param) {
    uint32_t *p = begin_cmd(GL_CMD_TEX_PARAMETERI, 12);
    p[0] = target; p[1] = pname; p[2] = (uint32_t)param;
}

void glActiveTexture(GLenum texture) {
    GLTRACE("glActiveTexture(0x%x)\n", texture);
    uint32_t *p = begin_cmd(GL_CMD_ACTIVE_TEXTURE, 4);
    p[0] = texture;
}

void glClientActiveTexture(GLenum texture) {
    GLTRACE("glClientActiveTexture(0x%x)\n", texture);
    active_client_tex_unit = texture - 0x84C0; /* GL_TEXTURE0 = 0x84C0 */
    if (active_client_tex_unit < 0) active_client_tex_unit = 0;
    if (active_client_tex_unit >= MAX_TEX_UNITS) active_client_tex_unit = MAX_TEX_UNITS - 1;
    uint32_t *p = begin_cmd(GL_CMD_CLIENT_ACTIVE_TEXTURE, 4);
    p[0] = texture;
}

/* --- Matrices --- */

void glMatrixMode(GLenum mode) {
    GLTRACE("glMatrixMode(0x%x)\n", mode);
    uint32_t *p = begin_cmd(GL_CMD_MATRIX_MODE, 4);
    p[0] = mode;
}

void glLoadIdentity(void) {
    GLTRACE("glLoadIdentity()\n");
    begin_cmd(GL_CMD_LOAD_IDENTITY, 0);
}

void glLoadMatrixf(const GLfloat *m) {
    float *p = begin_cmd(GL_CMD_LOAD_MATRIXF, 64);
    memcpy(p, m, 64);
}

void glMultMatrixf(const GLfloat *m) {
    float *p = begin_cmd(GL_CMD_MULT_MATRIXF, 64);
    memcpy(p, m, 64);
}

void glPushMatrix(void) {
    GLTRACE("glPushMatrix()\n");
    begin_cmd(GL_CMD_PUSH_MATRIX, 0);
}

void glPopMatrix(void) {
    GLTRACE("glPopMatrix()\n");
    begin_cmd(GL_CMD_POP_MATRIX, 0);
}

void glOrthof(GLfloat left, GLfloat right, GLfloat bottom, GLfloat top,
              GLfloat near, GLfloat far) {
    GLTRACE("glOrthof(%f,%f,%f,%f,%f,%f)\n", left, right, bottom, top, near, far);
    float *p = begin_cmd(GL_CMD_ORTHOF, 24);
    p[0] = left; p[1] = right; p[2] = bottom; p[3] = top; p[4] = near; p[5] = far;
}

void glFrustumf(GLfloat left, GLfloat right, GLfloat bottom, GLfloat top,
                GLfloat near, GLfloat far) {
    float *p = begin_cmd(GL_CMD_FRUSTUMF, 24);
    p[0] = left; p[1] = right; p[2] = bottom; p[3] = top; p[4] = near; p[5] = far;
}

void glTranslatef(GLfloat x, GLfloat y, GLfloat z) {
    float *p = begin_cmd(GL_CMD_TRANSLATEF, 12);
    p[0] = x; p[1] = y; p[2] = z;
}

void glRotatef(GLfloat angle, GLfloat x, GLfloat y, GLfloat z) {
    float *p = begin_cmd(GL_CMD_ROTATEF, 16);
    p[0] = angle; p[1] = x; p[2] = y; p[3] = z;
}

void glScalef(GLfloat x, GLfloat y, GLfloat z) {
    float *p = begin_cmd(GL_CMD_SCALEF, 12);
    p[0] = x; p[1] = y; p[2] = z;
}

/* --- Vertex Arrays --- */

void glEnableClientState(GLenum array) {
    GLTRACE("glEnableClientState(0x%x) [client_tex_unit=%d]\n", array, active_client_tex_unit);
    switch (array) {
        case GL_VERTEX_ARRAY:       vertex_array.enabled = 1; break;
        case GL_TEXTURE_COORD_ARRAY: texcoord_array[active_client_tex_unit].enabled = 1; break;
        case GL_COLOR_ARRAY:        color_array.enabled = 1; break;
        case GL_NORMAL_ARRAY:       normal_array.enabled = 1; break;
    }
    uint32_t *p = begin_cmd(GL_CMD_ENABLE_CLIENT_STATE, 4);
    p[0] = array;
}

void glDisableClientState(GLenum array) {
    GLTRACE("glDisableClientState(0x%x) [client_tex_unit=%d]\n", array, active_client_tex_unit);
    switch (array) {
        case GL_VERTEX_ARRAY:       vertex_array.enabled = 0; break;
        case GL_TEXTURE_COORD_ARRAY: texcoord_array[active_client_tex_unit].enabled = 0; break;
        case GL_COLOR_ARRAY:        color_array.enabled = 0; break;
        case GL_NORMAL_ARRAY:       normal_array.enabled = 0; break;
    }
    uint32_t *p = begin_cmd(GL_CMD_DISABLE_CLIENT_STATE, 4);
    p[0] = array;
}

void glVertexPointer(GLint size, GLenum type, GLsizei stride, const GLvoid *pointer) {
    GLTRACE("glVertexPointer(%d, 0x%x, %d, %p)\n", size, type, stride, pointer);
    vertex_array.pointer = pointer;
    vertex_array.size = size;
    vertex_array.type = type;
    vertex_array.stride = stride;
    /* Don't emit command yet — data captured at draw time */
}

void glTexCoordPointer(GLint size, GLenum type, GLsizei stride, const GLvoid *pointer) {
    GLTRACE("glTexCoordPointer(%d, 0x%x, %d, %p) [unit=%d]\n", size, type, stride, pointer, active_client_tex_unit);
    texcoord_array[active_client_tex_unit].pointer = pointer;
    texcoord_array[active_client_tex_unit].size = size;
    texcoord_array[active_client_tex_unit].type = type;
    texcoord_array[active_client_tex_unit].stride = stride;
}

void glColorPointer(GLint size, GLenum type, GLsizei stride, const GLvoid *pointer) {
    color_array.pointer = pointer;
    color_array.size = size;
    color_array.type = type;
    color_array.stride = stride;
}

void glNormalPointer(GLenum type, GLsizei stride, const GLvoid *pointer) {
    normal_array.pointer = pointer;
    normal_array.size = 3;
    normal_array.type = type;
    normal_array.stride = stride;
}

/* Capture vertex array data inline at draw time */
static void emit_array_data(uint32_t array_type, const void *pointer,
                             GLint size, GLenum type, GLsizei stride,
                             GLint first, GLsizei count, uint32_t cmd_id) {
    if (!pointer) return;
    int actual_stride = compute_stride(size, type, stride);
    uint32_t data_size = count * actual_stride;

    /* Emit as a pointer command with inline data:
     * [cmd_id] [total_size] [array_type] [size] [type] [stride] [count] [data...] */
    uint32_t *p = begin_cmd(cmd_id, 20 + data_size);
    p[0] = array_type;
    p[1] = size;
    p[2] = type;
    p[3] = actual_stride;
    p[4] = count;
    /* Copy interleaved vertex data */
    const char *src = (const char *)pointer + first * actual_stride;
    memcpy(p + 5, src, data_size);
}

void glDrawArrays(GLenum mode, GLint first, GLsizei count) {
    GLTRACE("glDrawArrays(0x%x, %d, %d)\n", mode, first, count);

    if (count <= 0) return;

    /* If using VBOs, just send the command — server has the data */
    if (current_array_buffer != 0) {
        /* Send VBO-based draw: server uses bound buffer data */
        uint32_t *p = begin_cmd(GL_CMD_DRAW_ARRAYS, 12);
        p[0] = mode;
        p[1] = first;
        p[2] = count;
        return;
    }

    /* Capture client-side array data inline */
    if (vertex_array.enabled && vertex_array.pointer) {
        emit_array_data(GL_VERTEX_ARRAY, vertex_array.pointer,
                        vertex_array.size, vertex_array.type,
                        vertex_array.stride, first, count, GL_CMD_VERTEX_POINTER);
    }
    /* Emit texture coord data for each enabled texture unit */
    for (int u = 0; u < MAX_TEX_UNITS; u++) {
        if (texcoord_array[u].enabled && texcoord_array[u].pointer) {
            /* Switch server to the right client texture unit */
            uint32_t *tp = begin_cmd(GL_CMD_CLIENT_ACTIVE_TEXTURE, 4);
            tp[0] = 0x84C0 + u; /* GL_TEXTURE0 + u */
            emit_array_data(GL_TEXTURE_COORD_ARRAY, texcoord_array[u].pointer,
                            texcoord_array[u].size, texcoord_array[u].type,
                            texcoord_array[u].stride, first, count, GL_CMD_TEX_COORD_POINTER);
        }
    }
    if (color_array.enabled && color_array.pointer) {
        emit_array_data(GL_COLOR_ARRAY, color_array.pointer,
                        color_array.size, color_array.type,
                        color_array.stride, first, count, GL_CMD_COLOR_POINTER);
    }
    if (normal_array.enabled && normal_array.pointer) {
        emit_array_data(GL_NORMAL_ARRAY, normal_array.pointer,
                        normal_array.size, normal_array.type,
                        normal_array.stride, first, count, GL_CMD_NORMAL_POINTER);
    }

    uint32_t *p = begin_cmd(GL_CMD_DRAW_ARRAYS, 12);
    p[0] = mode;
    p[1] = first;
    p[2] = count;
}

void glDrawElements(GLenum mode, GLsizei count, GLenum type, const GLvoid *indices) {
    GLTRACE("glDrawElements(0x%x, %d, 0x%x, %p)\n", mode, count, type, indices);

    if (count <= 0) return;

    /* Compute index data size */
    int idx_size = (type == GL_UNSIGNED_SHORT) ? 2 : 1;
    uint32_t idx_data_size = count * idx_size;

    /* Find max index for array data capture */
    int max_idx = 0;
    if (current_element_buffer == 0 && indices) {
        for (int i = 0; i < count; i++) {
            int idx;
            if (type == GL_UNSIGNED_SHORT)
                idx = ((const unsigned short *)indices)[i];
            else
                idx = ((const unsigned char *)indices)[i];
            if (idx > max_idx) max_idx = idx;
        }
    }
    int vertex_count = max_idx + 1;

    /* Capture vertex data (if not using VBO) */
    if (current_array_buffer == 0) {
        if (vertex_array.enabled && vertex_array.pointer) {
            emit_array_data(GL_VERTEX_ARRAY, vertex_array.pointer,
                            vertex_array.size, vertex_array.type,
                            vertex_array.stride, 0, vertex_count, GL_CMD_VERTEX_POINTER);
        }
        /* Emit texture coord data for each enabled texture unit */
        for (int u = 0; u < MAX_TEX_UNITS; u++) {
            if (texcoord_array[u].enabled && texcoord_array[u].pointer) {
                uint32_t *tp = begin_cmd(GL_CMD_CLIENT_ACTIVE_TEXTURE, 4);
                tp[0] = 0x84C0 + u;
                emit_array_data(GL_TEXTURE_COORD_ARRAY, texcoord_array[u].pointer,
                                texcoord_array[u].size, texcoord_array[u].type,
                                texcoord_array[u].stride, 0, vertex_count, GL_CMD_TEX_COORD_POINTER);
            }
        }
        if (color_array.enabled && color_array.pointer) {
            emit_array_data(GL_COLOR_ARRAY, color_array.pointer,
                            color_array.size, color_array.type,
                            color_array.stride, 0, vertex_count, GL_CMD_COLOR_POINTER);
        }
        if (normal_array.enabled && normal_array.pointer) {
            emit_array_data(GL_NORMAL_ARRAY, normal_array.pointer,
                            normal_array.size, normal_array.type,
                            normal_array.stride, 0, vertex_count, GL_CMD_NORMAL_POINTER);
        }
    }

    /* Emit draw elements command with inline index data */
    uint32_t has_inline_idx = (current_element_buffer == 0) ? 1 : 0;
    uint32_t total_payload = 16 + (has_inline_idx ? idx_data_size : 0);
    uint32_t *p = begin_cmd(GL_CMD_DRAW_ELEMENTS, total_payload);
    p[0] = mode;
    p[1] = count;
    p[2] = type;
    p[3] = has_inline_idx;
    if (has_inline_idx && indices) {
        memcpy(p + 4, indices, idx_data_size);
    }
}

/* --- FBOs --- */

void glGenFramebuffersOES(GLsizei n, GLuint *framebuffers) {
    GLTRACE("glGenFramebuffersOES(%d)\n", n);
    static GLuint next_fbo = 1;
    for (int i = 0; i < n; i++) framebuffers[i] = next_fbo++;
    uint32_t *p = begin_cmd(GL_CMD_GEN_FRAMEBUFFERS, 4 + n * 4);
    p[0] = n;
    memcpy(p + 1, framebuffers, n * 4);
}

void glDeleteFramebuffersOES(GLsizei n, const GLuint *framebuffers) {
    uint32_t *p = begin_cmd(GL_CMD_DELETE_FRAMEBUFFERS, 4 + n * 4);
    p[0] = n;
    memcpy(p + 1, framebuffers, n * 4);
}

void glBindFramebufferOES(GLenum target, GLuint framebuffer) {
    GLTRACE("glBindFramebufferOES(0x%x, %u)\n", target, framebuffer);
    uint32_t *p = begin_cmd(GL_CMD_BIND_FRAMEBUFFER, 8);
    p[0] = target; p[1] = framebuffer;
}

void glFramebufferTexture2DOES(GLenum target, GLenum attachment, GLenum textarget,
                                GLuint texture, GLint level) {
    GLTRACE("glFramebufferTexture2DOES(0x%x, 0x%x, 0x%x, %u, %d)\n",
            target, attachment, textarget, texture, level);
    uint32_t *p = begin_cmd(GL_CMD_FRAMEBUFFER_TEXTURE_2D, 20);
    p[0] = target; p[1] = attachment; p[2] = textarget; p[3] = texture; p[4] = level;
}

void glFramebufferRenderbufferOES(GLenum target, GLenum attachment,
                                   GLenum renderbuffertarget, GLuint renderbuffer) {
    uint32_t *p = begin_cmd(GL_CMD_FRAMEBUFFER_RENDERBUFFER, 16);
    p[0] = target; p[1] = attachment; p[2] = renderbuffertarget; p[3] = renderbuffer;
}

GLenum glCheckFramebufferStatusOES(GLenum target) {
    (void)target;
    return 0x8CD5; /* GL_FRAMEBUFFER_COMPLETE_OES */
}

/* --- RBOs --- */

void glGenRenderbuffersOES(GLsizei n, GLuint *renderbuffers) {
    static GLuint next_rbo = 1;
    for (int i = 0; i < n; i++) renderbuffers[i] = next_rbo++;
    uint32_t *p = begin_cmd(GL_CMD_GEN_RENDERBUFFERS, 4 + n * 4);
    p[0] = n;
    memcpy(p + 1, renderbuffers, n * 4);
}

void glDeleteRenderbuffersOES(GLsizei n, const GLuint *renderbuffers) {
    uint32_t *p = begin_cmd(GL_CMD_DELETE_RENDERBUFFERS, 4 + n * 4);
    p[0] = n;
    memcpy(p + 1, renderbuffers, n * 4);
}

void glBindRenderbufferOES(GLenum target, GLuint renderbuffer) {
    uint32_t *p = begin_cmd(GL_CMD_BIND_RENDERBUFFER, 8);
    p[0] = target; p[1] = renderbuffer;
}

void glRenderbufferStorageOES(GLenum target, GLenum internalformat,
                               GLsizei width, GLsizei height) {
    uint32_t *p = begin_cmd(GL_CMD_RENDERBUFFER_STORAGE, 16);
    p[0] = target; p[1] = internalformat; p[2] = width; p[3] = height;
}

/* --- VBOs --- */

void glGenBuffers(GLsizei n, GLuint *buffers) {
    static GLuint next_vbo = 1;
    for (int i = 0; i < n; i++) buffers[i] = next_vbo++;
    uint32_t *p = begin_cmd(GL_CMD_GEN_BUFFERS, 4 + n * 4);
    p[0] = n;
    memcpy(p + 1, buffers, n * 4);
}

void glDeleteBuffers(GLsizei n, const GLuint *buffers) {
    uint32_t *p = begin_cmd(GL_CMD_DELETE_BUFFERS, 4 + n * 4);
    p[0] = n;
    memcpy(p + 1, buffers, n * 4);
}

void glBindBuffer(GLenum target, GLuint buffer) {
    if (target == GL_ARRAY_BUFFER) current_array_buffer = buffer;
    else if (target == GL_ELEMENT_ARRAY_BUFFER) current_element_buffer = buffer;
    uint32_t *p = begin_cmd(GL_CMD_BIND_BUFFER, 8);
    p[0] = target; p[1] = buffer;
}

void glBufferData(GLenum target, GLsizei size, const GLvoid *data, GLenum usage) {
    uint32_t *p = begin_cmd(GL_CMD_BUFFER_DATA, 12 + (data ? size : 0));
    p[0] = target;
    p[1] = size;
    p[2] = usage;
    if (data && size > 0) {
        memcpy(p + 3, data, size);
    }
}

void glBufferSubData(GLenum target, GLint offset, GLsizei size, const GLvoid *data) {
    uint32_t *p = begin_cmd(GL_CMD_BUFFER_SUB_DATA, 12 + size);
    p[0] = target;
    p[1] = offset;
    p[2] = size;
    if (data && size > 0) {
        memcpy(p + 3, data, size);
    }
}

/* --- Lighting --- */

void glLightf(GLenum light, GLenum pname, GLfloat param) {
    void *p = begin_cmd(GL_CMD_LIGHTF, 12);
    ((uint32_t *)p)[0] = light;
    ((uint32_t *)p)[1] = pname;
    ((float *)((char *)p + 8))[0] = param;
}

void glLightfv(GLenum light, GLenum pname, const GLfloat *params) {
    void *p = begin_cmd(GL_CMD_LIGHTFV, 8 + 16);
    ((uint32_t *)p)[0] = light;
    ((uint32_t *)p)[1] = pname;
    memcpy((char *)p + 8, params, 16); /* 4 floats max */
}

void glGetLightfv(GLenum light, GLenum pname, GLfloat *params) {
    /* Can't round-trip to server; return reasonable defaults */
    (void)light;
    GLTRACE("glGetLightfv(0x%x, 0x%x) [stub]\n", light, pname);
    if (params) {
        switch (pname) {
            case 0x1200: /* GL_AMBIENT */
                params[0] = params[1] = params[2] = 0.0f; params[3] = 1.0f; break;
            case 0x1201: /* GL_DIFFUSE */
            case 0x1202: /* GL_SPECULAR */
                params[0] = params[1] = params[2] = params[3] = 1.0f; break;
            case 0x1203: /* GL_POSITION */
                params[0] = params[1] = params[3] = 0.0f; params[2] = 1.0f; break;
            default:
                params[0] = params[1] = params[2] = params[3] = 0.0f; break;
        }
    }
}

void glLightModelf(GLenum pname, GLfloat param) {
    void *p = begin_cmd(GL_CMD_LIGHT_MODELF, 8);
    ((uint32_t *)p)[0] = pname;
    ((float *)((char *)p + 4))[0] = param;
}

void glLightModelfv(GLenum pname, const GLfloat *params) {
    void *p = begin_cmd(GL_CMD_LIGHT_MODELFV, 4 + 16);
    ((uint32_t *)p)[0] = pname;
    memcpy((char *)p + 4, params, 16);
}

void glMaterialf(GLenum face, GLenum pname, GLfloat param) {
    void *p = begin_cmd(GL_CMD_MATERIALF, 12);
    ((uint32_t *)p)[0] = face;
    ((uint32_t *)p)[1] = pname;
    ((float *)((char *)p + 8))[0] = param;
}

void glMaterialfv(GLenum face, GLenum pname, const GLfloat *params) {
    void *p = begin_cmd(GL_CMD_MATERIALFV, 8 + 16);
    ((uint32_t *)p)[0] = face;
    ((uint32_t *)p)[1] = pname;
    memcpy((char *)p + 8, params, 16);
}

/* --- Fog --- */

void glFogf(GLenum pname, GLfloat param) {
    void *p = begin_cmd(GL_CMD_FOGF, 8);
    ((uint32_t *)p)[0] = pname;
    ((float *)((char *)p + 4))[0] = param;
}

void glFogfv(GLenum pname, const GLfloat *params) {
    void *p = begin_cmd(GL_CMD_FOGFV, 4 + 16);
    ((uint32_t *)p)[0] = pname;
    memcpy((char *)p + 4, params, 16);
}

void glFogi(GLenum pname, GLint param) {
    uint32_t *p = begin_cmd(GL_CMD_FOGI, 8);
    p[0] = pname; p[1] = (uint32_t)param;
}

/* --- Misc --- */

void glFlush(void) {
    begin_cmd(GL_CMD_FLUSH, 0);
}

void glFinish(void) {
    begin_cmd(GL_CMD_FINISH, 0);
}

void glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height,
                  GLenum format, GLenum type, GLvoid *pixels) {
    /* Can't really relay this back, just zero the buffer */
    (void)x; (void)y; (void)format; (void)type;
    if (pixels) memset(pixels, 0, width * height * 4);
}

GLenum glGetError(void) {
    return 0; /* GL_NO_ERROR */
}

void glGetIntegerv(GLenum pname, GLint *params) {
    if (!params) return;
    switch (pname) {
        case 0x0D33: *params = 2048; break;  /* GL_MAX_TEXTURE_SIZE */
        case 0x0D32: *params = 2; break;     /* GL_MAX_TEXTURE_UNITS (multitexture) */
        case 0x0D50: *params = 8; break;     /* GL_SUBPIXEL_BITS */
        case 0x0D52: *params = 8; break;     /* GL_RED_BITS */
        case 0x0D53: *params = 8; break;     /* GL_GREEN_BITS */
        case 0x0D54: *params = 8; break;     /* GL_BLUE_BITS */
        case 0x0D55: *params = 8; break;     /* GL_ALPHA_BITS */
        case 0x0D56: *params = 24; break;    /* GL_DEPTH_BITS */
        case 0x0D57: *params = 8; break;     /* GL_STENCIL_BITS */
        case 0x8824: *params = 0x8CD5; break; /* GL_MAX_DRAW_BUFFERS = COMPLETE */
        case 0x8D57: *params = 4; break;     /* GL_MAX_SAMPLES */
        default: *params = 0; break;
    }
}

void glGetFloatv(GLenum pname, GLfloat *params) {
    if (!params) return;
    switch (pname) {
        case 0x846E: /* GL_ALIASED_POINT_SIZE_RANGE */
            params[0] = 1.0f; params[1] = 256.0f; break;
        case 0x846D: /* GL_ALIASED_LINE_WIDTH_RANGE */
            params[0] = 1.0f; params[1] = 16.0f; break;
        default:
            params[0] = 0.0f; break;
    }
}

const GLubyte *glGetString(GLenum name) {
    switch (name) {
        case 0x1F00: return (const GLubyte *)"Qualcomm";                  /* GL_VENDOR */
        case 0x1F01: return (const GLubyte *)"Adreno (TM) 220";          /* GL_RENDERER */
        case 0x1F02: return (const GLubyte *)"OpenGL ES-CM 1.1";         /* GL_VERSION */
        case 0x1F03: return (const GLubyte *)                             /* GL_EXTENSIONS */
            "GL_OES_framebuffer_object "
            "GL_OES_rgb8_rgba8 "
            "GL_OES_depth24 "
            "GL_OES_stencil8 "
            "GL_OES_compressed_ETC1_RGB8_texture "
            "GL_OES_mapbuffer "
            "GL_OES_matrix_palette "
            "GL_OES_extended_matrix_palette "
            "GL_OES_point_sprite "
            "GL_OES_point_size_array "
            "GL_OES_draw_texture "
            "GL_OES_element_index_uint "
            "GL_OES_texture_npot "
            "GL_OES_texture_cube_map "
            "GL_OES_texture_mirrored_repeat "
            "GL_OES_blend_subtract "
            "GL_OES_blend_func_separate "
            "GL_OES_blend_equation_separate "
            "GL_OES_stencil_wrap "
            "GL_OES_packed_depth_stencil "
            "GL_OES_depth32 "
            "GL_OES_fbo_render_mipmap "
            "GL_OES_read_format "
            "GL_OES_fixed_point "
            "GL_OES_single_precision "
            "GL_OES_byte_coordinates "
            "GL_EXT_texture_format_BGRA8888 "
            "GL_AMD_compressed_ATC_texture "
            "GL_ATI_texture_compression_atitc "
            "GL_OES_texture_half_float "
            "GL_OES_texture_half_float_linear "
            "GL_QCOM_tiled_rendering "
            "GL_QCOM_writeonly_rendering "
            "GL_EXT_multi_draw_arrays";
        default: return (const GLubyte *)"";
    }
}

GLboolean glIsEnabled(GLenum cap) {
    (void)cap;
    return 0;
}

GLboolean glIsTexture(GLuint texture) {
    (void)texture;
    return texture > 0 ? 1 : 0;
}

/* --- GL_OES_mapbuffer --- */

static struct {
    void *mapped;
    GLsizei size;
} buffer_map_state[MAX_TEX_UNITS] = {{0}};

void *glMapBufferOES(GLenum target, GLenum access) {
    (void)access;
    GLTRACE("glMapBufferOES(0x%x, 0x%x) [stub]\n", target, access);
    /* Return a temp buffer; real data was already uploaded via glBufferData */
    /* We track a small scratch buffer per target */
    int idx = (target == GL_ELEMENT_ARRAY_BUFFER) ? 1 : 0;
    if (!buffer_map_state[idx].mapped) {
        buffer_map_state[idx].size = 65536;
        buffer_map_state[idx].mapped = calloc(1, buffer_map_state[idx].size);
    }
    return buffer_map_state[idx].mapped;
}

GLboolean glUnmapBufferOES(GLenum target) {
    GLTRACE("glUnmapBufferOES(0x%x) [stub]\n", target);
    /* In a full implementation we'd upload the modified data back.
     * For now, games that map buffers mostly read from them. */
    (void)target;
    return 1; /* GL_TRUE */
}

void glGetBufferPointervOES(GLenum target, GLenum pname, void **params) {
    (void)pname;
    int idx = (target == GL_ELEMENT_ARRAY_BUFFER) ? 1 : 0;
    if (params) *params = buffer_map_state[idx].mapped;
}

/* --- GL_OES_matrix_palette --- */

void glCurrentPaletteMatrixOES(GLuint index) {
    GLTRACE("glCurrentPaletteMatrixOES(%u) [stub]\n", index);
    (void)index;
}

void glLoadPaletteFromModelViewMatrixOES(void) {
    GLTRACE("glLoadPaletteFromModelViewMatrixOES() [stub]\n");
}

void glMatrixIndexPointerOES(GLint size, GLenum type, GLsizei stride, const GLvoid *pointer) {
    GLTRACE("glMatrixIndexPointerOES(%d) [stub]\n", size);
    (void)size; (void)type; (void)stride; (void)pointer;
}

void glWeightPointerOES(GLint size, GLenum type, GLsizei stride, const GLvoid *pointer) {
    GLTRACE("glWeightPointerOES(%d) [stub]\n", size);
    (void)size; (void)type; (void)stride; (void)pointer;
}

/* --- GL_OES_draw_texture --- */

void glDrawTexfOES(GLfloat x, GLfloat y, GLfloat z, GLfloat w, GLfloat h) {
    GLTRACE("glDrawTexfOES(%f,%f,%f,%f,%f) [stub]\n", x, y, z, w, h);
    (void)x; (void)y; (void)z; (void)w; (void)h;
}

void glDrawTexiOES(GLint x, GLint y, GLint z, GLint w, GLint h) {
    GLTRACE("glDrawTexiOES(%d,%d,%d,%d,%d) [stub]\n", x, y, z, w, h);
    (void)x; (void)y; (void)z; (void)w; (void)h;
}

void glDrawTexfvOES(const GLfloat *coords) {
    (void)coords;
}

void glDrawTexivOES(const GLint *coords) {
    (void)coords;
}

/* --- GL_OES_blend_func/equation_separate --- */

void glBlendFuncSeparateOES(GLenum srcRGB, GLenum dstRGB, GLenum srcA, GLenum dstA) {
    GLTRACE("glBlendFuncSeparateOES(0x%x,0x%x,0x%x,0x%x)\n", srcRGB, dstRGB, srcA, dstA);
    uint32_t *p = begin_cmd(GL_CMD_BLEND_FUNC_SEPARATE, 16);
    p[0] = srcRGB; p[1] = dstRGB; p[2] = srcA; p[3] = dstA;
}

void glBlendEquationSeparateOES(GLenum modeRGB, GLenum modeAlpha) {
    uint32_t *p = begin_cmd(GL_CMD_BLEND_EQUATION_SEPARATE, 8);
    p[0] = modeRGB; p[1] = modeAlpha;
}

void glBlendEquationOES(GLenum mode) {
    uint32_t *p = begin_cmd(GL_CMD_BLEND_EQUATION, 4);
    p[0] = mode;
}

/* ======================================================================
 * Missing core float functions
 * ====================================================================== */

void glClearDepthf(GLclampf depth) {
    float *p = begin_cmd(GL_CMD_CLEAR_DEPTHF, 4);
    p[0] = depth;
}

void glClearStencil(GLint s) {
    uint32_t *p = begin_cmd(GL_CMD_CLEAR_STENCIL, 4);
    p[0] = (uint32_t)s;
}

void glNormal3f(GLfloat nx, GLfloat ny, GLfloat nz) {
    float *p = begin_cmd(GL_CMD_NORMAL3F, 12);
    p[0] = nx; p[1] = ny; p[2] = nz;
}

void glMultiTexCoord4f(GLenum target, GLfloat s, GLfloat t, GLfloat r, GLfloat q) {
    float *p = begin_cmd(GL_CMD_MULTI_TEX_COORD4F, 20);
    ((uint32_t *)p)[0] = target;
    p[1] = s; p[2] = t; p[3] = r; p[4] = q;
}

void glClipPlanef(GLenum plane, const GLfloat *equation) {
    void *p = begin_cmd(GL_CMD_CLIP_PLANEF, 4 + 16);
    ((uint32_t *)p)[0] = plane;
    memcpy((char *)p + 4, equation, 16);
}

void glPointParameterf(GLenum pname, GLfloat param) {
    void *p = begin_cmd(GL_CMD_POINT_PARAMETERF, 8);
    ((uint32_t *)p)[0] = pname;
    ((float *)((char *)p + 4))[0] = param;
}

void glPointParameterfv(GLenum pname, const GLfloat *params) {
    void *p = begin_cmd(GL_CMD_POINT_PARAMETERFV, 4 + 12);
    ((uint32_t *)p)[0] = pname;
    memcpy((char *)p + 4, params, 12); /* 3 floats max (attenuation) */
}

void glSampleCoverage(GLclampf value, GLboolean invert) {
    void *p = begin_cmd(GL_CMD_SAMPLE_COVERAGE, 8);
    ((float *)p)[0] = value;
    ((uint32_t *)p)[1] = invert;
}

void glLogicOp(GLenum opcode) {
    uint32_t *p = begin_cmd(GL_CMD_LOGIC_OP, 4);
    p[0] = opcode;
}

void glTexEnviv(GLenum target, GLenum pname, const GLint *params) {
    uint32_t *p = begin_cmd(GL_CMD_TEX_ENVIV, 8 + 16);
    p[0] = target; p[1] = pname;
    memcpy(p + 2, params, 16);
}

void glTexParameterfv(GLenum target, GLenum pname, const GLfloat *params) {
    void *p = begin_cmd(GL_CMD_TEX_PARAMETERFV, 8 + 16);
    ((uint32_t *)p)[0] = target;
    ((uint32_t *)p)[1] = pname;
    memcpy((char *)p + 8, params, 16);
}

void glTexParameteriv(GLenum target, GLenum pname, const GLint *params) {
    uint32_t *p = begin_cmd(GL_CMD_TEX_PARAMETERIV, 8 + 16);
    p[0] = target; p[1] = pname;
    memcpy(p + 2, params, 16);
}

void glCompressedTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset,
                                GLsizei width, GLsizei height, GLenum format,
                                GLsizei imageSize, const GLvoid *data) {
    uint32_t *p = begin_cmd(GL_CMD_COMPRESSED_TEX_SUB_IMAGE_2D, 32 + imageSize);
    p[0] = target; p[1] = level; p[2] = xoffset; p[3] = yoffset;
    p[4] = width; p[5] = height; p[6] = format; p[7] = imageSize;
    if (imageSize > 0 && data) {
        memcpy(p + 8, data, imageSize);
    }
}

void glCopyTexImage2D(GLenum target, GLint level, GLenum internalformat,
                       GLint x, GLint y, GLsizei width, GLsizei height, GLint border) {
    uint32_t *p = begin_cmd(GL_CMD_COPY_TEX_IMAGE_2D, 28);
    p[0] = target; p[1] = level; p[2] = internalformat;
    p[3] = x; p[4] = y; p[5] = width; p[6] = height;
}

void glCopyTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset,
                          GLint x, GLint y, GLsizei width, GLsizei height) {
    uint32_t *p = begin_cmd(GL_CMD_COPY_TEX_SUB_IMAGE_2D, 32);
    p[0] = target; p[1] = level; p[2] = xoffset; p[3] = yoffset;
    p[4] = x; p[5] = y; p[6] = width; p[7] = height;
}

void glGenerateMipmapOES(GLenum target) {
    uint32_t *p = begin_cmd(GL_CMD_GENERATE_MIPMAP, 4);
    p[0] = target;
}

void glGetMaterialfv(GLenum face, GLenum pname, GLfloat *params) {
    (void)face;
    if (!params) return;
    switch (pname) {
        case 0x1200: /* GL_AMBIENT */
            params[0] = 0.2f; params[1] = 0.2f; params[2] = 0.2f; params[3] = 1.0f; break;
        case 0x1201: /* GL_DIFFUSE */
            params[0] = 0.8f; params[1] = 0.8f; params[2] = 0.8f; params[3] = 1.0f; break;
        case 0x1202: /* GL_SPECULAR */
        case 0x1600: /* GL_EMISSION */
            params[0] = params[1] = params[2] = 0.0f; params[3] = 1.0f; break;
        case 0x1601: /* GL_SHININESS */
            params[0] = 0.0f; break;
        default:
            params[0] = params[1] = params[2] = params[3] = 0.0f; break;
    }
}

void glGetBooleanv(GLenum pname, GLboolean *params) {
    if (!params) return;
    *params = 0;
}

void glGetFixedv(GLenum pname, GLfixed *params) {
    if (!params) return;
    *params = 0;
}

void glGetPointerv(GLenum pname, void **params) {
    if (!params) return;
    *params = NULL;
}

void glGetBufferParameteriv(GLenum target, GLenum pname, GLint *params) {
    (void)target;
    if (!params) return;
    switch (pname) {
        case 0x8764: *params = 0; break;      /* GL_BUFFER_SIZE */
        case 0x8765: *params = 0x88E4; break;  /* GL_BUFFER_USAGE → GL_STATIC_DRAW */
        case 0x88BB: *params = 0x88B8; break;  /* GL_BUFFER_ACCESS → GL_WRITE_ONLY */
        case 0x88BC: *params = 0; break;        /* GL_BUFFER_MAPPED */
        default: *params = 0; break;
    }
}

void glGetClipPlanef(GLenum plane, GLfloat *equation) {
    if (equation) { equation[0] = equation[1] = equation[2] = equation[3] = 0.0f; }
}

void glGetTexEnvfv(GLenum target, GLenum pname, GLfloat *params) {
    (void)target;
    if (!params) return;
    params[0] = params[1] = params[2] = params[3] = 0.0f;
}

void glGetTexEnviv(GLenum target, GLenum pname, GLint *params) {
    (void)target;
    if (!params) return;
    switch (pname) {
        case 0x8571: *params = 0x8746; break;  /* GL_COMBINE_RGB → GL_MODULATE */
        default: *params = 0; break;
    }
}

void glGetTexParameterfv(GLenum target, GLenum pname, GLfloat *params) {
    (void)target;
    if (!params) return;
    params[0] = 0.0f;
}

void glGetTexParameteriv(GLenum target, GLenum pname, GLint *params) {
    (void)target;
    if (!params) return;
    switch (pname) {
        case 0x2801: *params = 0x2600; break;  /* GL_TEXTURE_MIN_FILTER → GL_NEAREST */
        case 0x2800: *params = 0x2600; break;  /* GL_TEXTURE_MAG_FILTER → GL_NEAREST */
        case 0x2802: *params = 0x2901; break;  /* GL_TEXTURE_WRAP_S → GL_REPEAT */
        case 0x2803: *params = 0x2901; break;  /* GL_TEXTURE_WRAP_T → GL_REPEAT */
        default: *params = 0; break;
    }
}

void glGetFramebufferAttachmentParameterivOES(GLenum target, GLenum attachment,
                                               GLenum pname, GLint *params) {
    (void)target; (void)attachment;
    if (!params) return;
    *params = 0;
}

void glGetRenderbufferParameterivOES(GLenum target, GLenum pname, GLint *params) {
    (void)target;
    if (!params) return;
    *params = 0;
}

GLboolean glIsBuffer(GLuint buffer) { return buffer > 0 ? 1 : 0; }
GLboolean glIsFramebufferOES(GLuint framebuffer) { return framebuffer > 0 ? 1 : 0; }
GLboolean glIsRenderbufferOES(GLuint renderbuffer) { return renderbuffer > 0 ? 1 : 0; }

/* ======================================================================
 * Fixed-point (x) variants — convert to float and call float version
 * ====================================================================== */

void glAlphaFuncx(GLenum func, GLfixed ref) { glAlphaFunc(func, x_to_cf(ref)); }
void glClearColorx(GLfixed r, GLfixed g, GLfixed b, GLfixed a) { glClearColor(x_to_cf(r), x_to_cf(g), x_to_cf(b), x_to_cf(a)); }
void glClearDepthx(GLfixed depth) { glClearDepthf(x_to_cf(depth)); }
void glColor4x(GLfixed r, GLfixed g, GLfixed b, GLfixed a) { glColor4f(x_to_f(r), x_to_f(g), x_to_f(b), x_to_f(a)); }
void glDepthRangex(GLfixed near, GLfixed far) { glDepthRangef(x_to_cf(near), x_to_cf(far)); }
void glFogx(GLenum pname, GLfixed param) { glFogf(pname, x_to_f(param)); }
void glFogxv(GLenum pname, const GLfixed *params) {
    GLfloat fp[4] = { x_to_f(params[0]), x_to_f(params[1]), x_to_f(params[2]), x_to_f(params[3]) };
    glFogfv(pname, fp);
}
void glFrustumx(GLfixed l, GLfixed r, GLfixed b, GLfixed t, GLfixed n, GLfixed f) {
    glFrustumf(x_to_f(l), x_to_f(r), x_to_f(b), x_to_f(t), x_to_f(n), x_to_f(f));
}
void glLightx(GLenum light, GLenum pname, GLfixed param) { glLightf(light, pname, x_to_f(param)); }
void glLightxv(GLenum light, GLenum pname, const GLfixed *params) {
    GLfloat fp[4] = { x_to_f(params[0]), x_to_f(params[1]), x_to_f(params[2]), x_to_f(params[3]) };
    glLightfv(light, pname, fp);
}
void glLightModelx(GLenum pname, GLfixed param) { glLightModelf(pname, x_to_f(param)); }
void glLightModelxv(GLenum pname, const GLfixed *params) {
    GLfloat fp[4] = { x_to_f(params[0]), x_to_f(params[1]), x_to_f(params[2]), x_to_f(params[3]) };
    glLightModelfv(pname, fp);
}
void glLineWidthx(GLfixed width) { glLineWidth(x_to_f(width)); }
void glLoadMatrixx(const GLfixed *m) {
    GLfloat fm[16]; for (int i = 0; i < 16; i++) fm[i] = x_to_f(m[i]);
    glLoadMatrixf(fm);
}
void glMaterialx(GLenum face, GLenum pname, GLfixed param) { glMaterialf(face, pname, x_to_f(param)); }
void glMaterialxv(GLenum face, GLenum pname, const GLfixed *params) {
    GLfloat fp[4] = { x_to_f(params[0]), x_to_f(params[1]), x_to_f(params[2]), x_to_f(params[3]) };
    glMaterialfv(face, pname, fp);
}
void glMultMatrixx(const GLfixed *m) {
    GLfloat fm[16]; for (int i = 0; i < 16; i++) fm[i] = x_to_f(m[i]);
    glMultMatrixf(fm);
}
void glMultiTexCoord4x(GLenum target, GLfixed s, GLfixed t, GLfixed r, GLfixed q) {
    glMultiTexCoord4f(target, x_to_f(s), x_to_f(t), x_to_f(r), x_to_f(q));
}
void glNormal3x(GLfixed nx, GLfixed ny, GLfixed nz) { glNormal3f(x_to_f(nx), x_to_f(ny), x_to_f(nz)); }
void glOrthox(GLfixed l, GLfixed r, GLfixed b, GLfixed t, GLfixed n, GLfixed f) {
    glOrthof(x_to_f(l), x_to_f(r), x_to_f(b), x_to_f(t), x_to_f(n), x_to_f(f));
}
void glPointParameterx(GLenum pname, GLfixed param) { glPointParameterf(pname, x_to_f(param)); }
void glPointParameterxv(GLenum pname, const GLfixed *params) {
    GLfloat fp[3] = { x_to_f(params[0]), x_to_f(params[1]), x_to_f(params[2]) };
    glPointParameterfv(pname, fp);
}
void glPointSizex(GLfixed size) { glPointSize(x_to_f(size)); }
void glPolygonOffsetx(GLfixed factor, GLfixed units) { glPolygonOffset(x_to_f(factor), x_to_f(units)); }
void glRotatex(GLfixed angle, GLfixed x, GLfixed y, GLfixed z) {
    glRotatef(x_to_f(angle), x_to_f(x), x_to_f(y), x_to_f(z));
}
void glSampleCoveragex(GLfixed value, GLboolean invert) { glSampleCoverage(x_to_cf(value), invert); }
void glScalex(GLfixed x, GLfixed y, GLfixed z) { glScalef(x_to_f(x), x_to_f(y), x_to_f(z)); }
void glTexEnvx(GLenum target, GLenum pname, GLfixed param) { glTexEnvi(target, pname, param); }
void glTexEnvxv(GLenum target, GLenum pname, const GLfixed *params) {
    GLfloat fp[4] = { x_to_f(params[0]), x_to_f(params[1]), x_to_f(params[2]), x_to_f(params[3]) };
    glTexEnvfv(target, pname, fp);
}
void glTexParameterx(GLenum target, GLenum pname, GLfixed param) { glTexParameteri(target, pname, param); }
void glTexParameterxv(GLenum target, GLenum pname, const GLfixed *params) {
    GLint ip[4] = { params[0], params[1], params[2], params[3] };
    glTexParameteriv(target, pname, ip);
}
void glTranslatex(GLfixed x, GLfixed y, GLfixed z) { glTranslatef(x_to_f(x), x_to_f(y), x_to_f(z)); }
void glClipPlanex(GLenum plane, const GLfixed *equation) {
    GLfloat eq[4] = { x_to_f(equation[0]), x_to_f(equation[1]), x_to_f(equation[2]), x_to_f(equation[3]) };
    glClipPlanef(plane, eq);
}

/* Fixed-point query variants */
void glGetClipPlanex(GLenum plane, GLfixed *equation) {
    if (equation) { equation[0] = equation[1] = equation[2] = equation[3] = 0; }
}
void glGetLightxv(GLenum light, GLenum pname, GLfixed *params) {
    GLfloat fp[4];
    glGetLightfv(light, pname, fp);
    if (params) { for (int i = 0; i < 4; i++) params[i] = (GLfixed)(fp[i] * 65536.0f); }
}
void glGetMaterialxv(GLenum face, GLenum pname, GLfixed *params) {
    GLfloat fp[4];
    glGetMaterialfv(face, pname, fp);
    if (params) { for (int i = 0; i < 4; i++) params[i] = (GLfixed)(fp[i] * 65536.0f); }
}
void glGetTexEnvxv(GLenum target, GLenum pname, GLfixed *params) {
    if (params) *params = 0;
}
void glGetTexParameterxv(GLenum target, GLenum pname, GLfixed *params) {
    if (params) *params = 0;
}

/* ======================================================================
 * GL_OES_texture_cube_map (TexGen)
 * ====================================================================== */

void glTexGenfOES(GLenum coord, GLenum pname, GLfloat param) { (void)coord; (void)pname; (void)param; }
void glTexGenfvOES(GLenum coord, GLenum pname, const GLfloat *params) { (void)coord; (void)pname; (void)params; }
void glTexGeniOES(GLenum coord, GLenum pname, GLint param) { (void)coord; (void)pname; (void)param; }
void glTexGenivOES(GLenum coord, GLenum pname, const GLint *params) { (void)coord; (void)pname; (void)params; }
void glTexGenxOES(GLenum coord, GLenum pname, GLfixed param) { (void)coord; (void)pname; (void)param; }
void glTexGenxvOES(GLenum coord, GLenum pname, const GLfixed *params) { (void)coord; (void)pname; (void)params; }
void glGetTexGenfvOES(GLenum coord, GLenum pname, GLfloat *params) { if (params) params[0] = 0.0f; }
void glGetTexGenivOES(GLenum coord, GLenum pname, GLint *params) { if (params) *params = 0; }
void glGetTexGenxvOES(GLenum coord, GLenum pname, GLfixed *params) { if (params) *params = 0; }

/* ======================================================================
 * DrawTex short/fixed variants
 * ====================================================================== */

void glDrawTexsOES(short x, short y, short z, short w, short h) {
    glDrawTexiOES(x, y, z, w, h);
}
void glDrawTexsvOES(const short *coords) {
    glDrawTexiOES(coords[0], coords[1], coords[2], coords[3], coords[4]);
}
void glDrawTexxOES(GLfixed x, GLfixed y, GLfixed z, GLfixed w, GLfixed h) {
    glDrawTexfOES(x_to_f(x), x_to_f(y), x_to_f(z), x_to_f(w), x_to_f(h));
}
void glDrawTexxvOES(const GLfixed *coords) {
    glDrawTexfOES(x_to_f(coords[0]), x_to_f(coords[1]), x_to_f(coords[2]),
                  x_to_f(coords[3]), x_to_f(coords[4]));
}

/* ======================================================================
 * EGL image OES (stubs — cross-process texture sharing, not needed)
 * ====================================================================== */

void glEGLImageTargetTexture2DOES(GLenum target, void *image) { (void)target; (void)image; }
void glEGLImageTargetRenderbufferStorageOES(GLenum target, void *image) { (void)target; (void)image; }

/* ======================================================================
 * QCOM vendor extensions (debug/profiling stubs)
 * ====================================================================== */

void glExtGetTexturesQCOM(GLuint *textures, GLint maxTextures, GLint *numTextures) {
    (void)textures; (void)maxTextures;
    if (numTextures) *numTextures = 0;
}
void glExtGetBuffersQCOM(GLuint *buffers, GLint maxBuffers, GLint *numBuffers) {
    (void)buffers; (void)maxBuffers;
    if (numBuffers) *numBuffers = 0;
}
void glExtGetFramebuffersQCOM(GLuint *framebuffers, GLint maxFramebuffers, GLint *numFramebuffers) {
    (void)framebuffers; (void)maxFramebuffers;
    if (numFramebuffers) *numFramebuffers = 0;
}
void glExtGetRenderbuffersQCOM(GLuint *renderbuffers, GLint maxRenderbuffers, GLint *numRenderbuffers) {
    (void)renderbuffers; (void)maxRenderbuffers;
    if (numRenderbuffers) *numRenderbuffers = 0;
}
void glExtGetProgramsQCOM(GLuint *programs, GLint maxPrograms, GLint *numPrograms) {
    (void)programs; (void)maxPrograms;
    if (numPrograms) *numPrograms = 0;
}
void glExtGetShadersQCOM(GLuint *shaders, GLint maxShaders, GLint *numShaders) {
    (void)shaders; (void)maxShaders;
    if (numShaders) *numShaders = 0;
}
void glExtGetTexLevelParameterivQCOM(GLuint texture, GLenum face, GLint level,
                                      GLenum pname, GLint *params) {
    (void)texture; (void)face; (void)level; (void)pname;
    if (params) *params = 0;
}
void glExtGetTexSubImageQCOM(GLenum target, GLint level, GLint xoffset, GLint yoffset,
                              GLint zoffset, GLsizei width, GLsizei height, GLsizei depth,
                              GLenum format, GLenum type, void *texels) {
    (void)target; (void)level; (void)xoffset; (void)yoffset; (void)zoffset;
    (void)width; (void)height; (void)depth; (void)format; (void)type; (void)texels;
}
GLboolean glExtIsProgramBinaryQCOM(GLuint program) { (void)program; return 0; }
void glExtTexObjectStateOverrideiQCOM(GLenum target, GLenum pname, GLint param) {
    (void)target; (void)pname; (void)param;
}
void glExtGetBufferPointervQCOM(GLenum target, void **params) {
    (void)target;
    if (params) *params = NULL;
}

/* SDL_GL_GetProcAddress support — games call this to get extension functions */
void *SDL_GL_GetProcAddress_impl(const char *name);

/* Map of function names to our implementations */
typedef struct { const char *name; void *func; } GLProcEntry;

static const GLProcEntry gl_proc_table[] = {
    /* FBO OES */
    {"glGenFramebuffersOES", (void*)glGenFramebuffersOES},
    {"glDeleteFramebuffersOES", (void*)glDeleteFramebuffersOES},
    {"glBindFramebufferOES", (void*)glBindFramebufferOES},
    {"glFramebufferTexture2DOES", (void*)glFramebufferTexture2DOES},
    {"glFramebufferRenderbufferOES", (void*)glFramebufferRenderbufferOES},
    {"glCheckFramebufferStatusOES", (void*)glCheckFramebufferStatusOES},
    {"glIsFramebufferOES", (void*)glIsFramebufferOES},
    {"glGenRenderbuffersOES", (void*)glGenRenderbuffersOES},
    {"glDeleteRenderbuffersOES", (void*)glDeleteRenderbuffersOES},
    {"glBindRenderbufferOES", (void*)glBindRenderbufferOES},
    {"glRenderbufferStorageOES", (void*)glRenderbufferStorageOES},
    {"glIsRenderbufferOES", (void*)glIsRenderbufferOES},
    {"glGetFramebufferAttachmentParameterivOES", (void*)glGetFramebufferAttachmentParameterivOES},
    {"glGetRenderbufferParameterivOES", (void*)glGetRenderbufferParameterivOES},
    {"glGenerateMipmapOES", (void*)glGenerateMipmapOES},
    /* VBO */
    {"glGenBuffers", (void*)glGenBuffers},
    {"glDeleteBuffers", (void*)glDeleteBuffers},
    {"glBindBuffer", (void*)glBindBuffer},
    {"glBufferData", (void*)glBufferData},
    {"glBufferSubData", (void*)glBufferSubData},
    {"glIsBuffer", (void*)glIsBuffer},
    /* GL_OES_mapbuffer */
    {"glMapBufferOES", (void*)glMapBufferOES},
    {"glUnmapBufferOES", (void*)glUnmapBufferOES},
    {"glGetBufferPointervOES", (void*)glGetBufferPointervOES},
    /* GL_OES_matrix_palette */
    {"glCurrentPaletteMatrixOES", (void*)glCurrentPaletteMatrixOES},
    {"glLoadPaletteFromModelViewMatrixOES", (void*)glLoadPaletteFromModelViewMatrixOES},
    {"glMatrixIndexPointerOES", (void*)glMatrixIndexPointerOES},
    {"glWeightPointerOES", (void*)glWeightPointerOES},
    /* GL_OES_draw_texture */
    {"glDrawTexfOES", (void*)glDrawTexfOES},
    {"glDrawTexiOES", (void*)glDrawTexiOES},
    {"glDrawTexfvOES", (void*)glDrawTexfvOES},
    {"glDrawTexivOES", (void*)glDrawTexivOES},
    {"glDrawTexsOES", (void*)glDrawTexsOES},
    {"glDrawTexsvOES", (void*)glDrawTexsvOES},
    {"glDrawTexxOES", (void*)glDrawTexxOES},
    {"glDrawTexxvOES", (void*)glDrawTexxvOES},
    /* GL_OES_blend_func/equation_separate */
    {"glBlendFuncSeparateOES", (void*)glBlendFuncSeparateOES},
    {"glBlendEquationSeparateOES", (void*)glBlendEquationSeparateOES},
    {"glBlendEquationOES", (void*)glBlendEquationOES},
    /* GL_OES_texture_cube_map (TexGen) */
    {"glTexGenfOES", (void*)glTexGenfOES},
    {"glTexGenfvOES", (void*)glTexGenfvOES},
    {"glTexGeniOES", (void*)glTexGeniOES},
    {"glTexGenivOES", (void*)glTexGenivOES},
    {"glTexGenxOES", (void*)glTexGenxOES},
    {"glTexGenxvOES", (void*)glTexGenxvOES},
    {"glGetTexGenfvOES", (void*)glGetTexGenfvOES},
    {"glGetTexGenivOES", (void*)glGetTexGenivOES},
    {"glGetTexGenxvOES", (void*)glGetTexGenxvOES},
    /* GL_OES_point_sprite / GL_OES_point_size_array */
    {"glPointSizePointerOES", (void*)glPointSizePointerOES},
    /* EGL image */
    {"glEGLImageTargetTexture2DOES", (void*)glEGLImageTargetTexture2DOES},
    {"glEGLImageTargetRenderbufferStorageOES", (void*)glEGLImageTargetRenderbufferStorageOES},
    /* Core that games might look up */
    {"glActiveTexture", (void*)glActiveTexture},
    {"glClientActiveTexture", (void*)glClientActiveTexture},
    {"glCompressedTexImage2D", (void*)glCompressedTexImage2D},
    {"glCompressedTexSubImage2D", (void*)glCompressedTexSubImage2D},
    {"glMultiTexCoord4f", (void*)glMultiTexCoord4f},
    {"glSampleCoverage", (void*)glSampleCoverage},
    {"glClipPlanef", (void*)glClipPlanef},
    {"glPointParameterf", (void*)glPointParameterf},
    {"glPointParameterfv", (void*)glPointParameterfv},
    {NULL, NULL}
};

void *eglGetProcAddress(const char *name) {
    GLTRACE("eglGetProcAddress(%s)\n", name);
    for (const GLProcEntry *e = gl_proc_table; e->name; e++) {
        if (strcmp(e->name, name) == 0) return e->func;
    }
    /* Try dlsym on ourselves */
    void *sym = dlsym(NULL, name);
    if (sym) return sym;
    fprintf(stderr, "[GLES] eglGetProcAddress: NOT FOUND: %s\n", name);
    return NULL;
}

/* webOS-specific SDL extension — games call this to get GL proc addresses */
void *SDL_GLES_GetProcAddress(const char *name) {
    return eglGetProcAddress(name);
}

/* Swap buffers — called from SDL when game does SDL_GL_SwapBuffers */
void relay_swap_buffers(void) {
    GLTRACE("relay_swap_buffers()\n");
    begin_cmd(GL_CMD_SWAP_BUFFERS, 0);
    signal_frame();
}
