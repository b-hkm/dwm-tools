/* Image viewer: browses all PNG/JPEG files in a directory.
 *
 * Build:
 *   gcc -O2 -Wall -Wextra main.c -o viewer \
 *       $(pkg-config --cflags --libs glew glfw3 libpng libjpeg) -lm
 *
 * Run:
 *   ./viewer                 # browse images in the current directory
 *   ./viewer some_dir        # browse images in some_dir
 *   ./viewer pic.jpg         # start on a specific image
 *
 * Keys:
 *   right / down / n / space / page-down   next image
 *   left / up / p / backspace / page-up    previous image
 *   home / end                             first / last image
 *   mouse wheel / + / -                    zoom
 *   drag with left mouse button            pan
 *   0                                      fit to window
 *   1                                      actual size (1 image pixel = 1 screen pixel)
 *   f / F11                                toggle fullscreen
 *   esc / q                                quit
 */
#include <GL/glew.h>
#include <GLFW/glfw3.h>
#include <png.h>
#include <jpeglib.h>

#include <dirent.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

typedef struct {
    unsigned char *pixels; /* RGBA, 8 bits per channel */
    int width;
    int height;
} Image;

typedef struct {
    char **paths;
    int count;
    int index;
} Playlist;

static Playlist g_playlist;
static GLFWwindow *g_window;
static GLuint g_texture;
static int g_img_w = 1, g_img_h = 1;
static float g_zoom = 1.0f; /* 1.0 == fit to window */
static int g_fullscreen;
static int g_saved_x, g_saved_y, g_saved_w, g_saved_h;
static int g_dirty = 1;
static float g_pan_x, g_pan_y; /* offset in framebuffer pixels, 0 = centered */
static int g_dragging;
static double g_drag_x, g_drag_y;
static GLFWcursor *g_hand_cursor;

/* ------------------------------------------------------------------ */
/* Decoding                                                            */
/* ------------------------------------------------------------------ */

static int read_png(const char *path, Image *img)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "error: cannot open '%s'\n", path);
        return 0;
    }

    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png) {
        fclose(fp);
        return 0;
    }
    png_infop info = png_create_info_struct(png);
    if (!info) {
        png_destroy_read_struct(&png, NULL, NULL);
        fclose(fp);
        return 0;
    }
    if (setjmp(png_jmpbuf(png))) {
        fprintf(stderr, "error: '%s' is not a valid PNG\n", path);
        png_destroy_read_struct(&png, &info, NULL);
        fclose(fp);
        return 0;
    }

    png_init_io(png, fp);
    png_read_info(png, info);

    int width = (int)png_get_image_width(png, info);
    int height = (int)png_get_image_height(png, info);
    int color_type = png_get_color_type(png, info);
    int bit_depth = png_get_bit_depth(png, info);

    /* Normalise every PNG variant to 8-bit RGBA. */
    if (bit_depth == 16)
        png_set_strip_16(png);
    if (color_type == PNG_COLOR_TYPE_PALETTE)
        png_set_palette_to_rgb(png);
    if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8)
        png_set_expand_gray_1_2_4_to_8(png);
    if (png_get_valid(png, info, PNG_INFO_tRNS))
        png_set_tRNS_to_alpha(png);
    if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA)
        png_set_gray_to_rgb(png);
    png_set_add_alpha(png, 0xFF, PNG_FILLER_AFTER);
    png_read_update_info(png, info);

    size_t rowbytes = png_get_rowbytes(png, info);
    png_bytep *rows = malloc(sizeof(png_bytep) * (size_t)height);
    unsigned char *pixels = malloc(rowbytes * (size_t)height);
    if (!rows || !pixels) {
        fprintf(stderr, "error: out of memory\n");
        free(rows);
        free(pixels);
        png_destroy_read_struct(&png, &info, NULL);
        fclose(fp);
        return 0;
    }
    for (int y = 0; y < height; y++)
        rows[y] = pixels + (size_t)y * rowbytes;

    png_read_image(png, rows);
    png_read_end(png, NULL);

    free(rows);
    png_destroy_read_struct(&png, &info, NULL);
    fclose(fp);

    img->pixels = pixels;
    img->width = width;
    img->height = height;
    return 1;
}

static jmp_buf g_jpeg_jmp;

static void jpeg_on_error(j_common_ptr cinfo)
{
    (void)cinfo;
    longjmp(g_jpeg_jmp, 1);
}

static int read_jpeg(const char *path, Image *img)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "error: cannot open '%s'\n", path);
        return 0;
    }

    struct jpeg_decompress_struct cinfo;
    struct jpeg_error_mgr jerr;

    cinfo.err = jpeg_std_error(&jerr);
    jerr.error_exit = jpeg_on_error;

    if (setjmp(g_jpeg_jmp)) {
        fprintf(stderr, "error: '%s' is not a valid JPEG\n", path);
        jpeg_destroy_decompress(&cinfo);
        fclose(fp);
        return 0;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_stdio_src(&cinfo, fp);
    jpeg_read_header(&cinfo, TRUE);
    cinfo.out_color_space = JCS_RGB;
    jpeg_start_decompress(&cinfo);

    int width = (int)cinfo.output_width;
    int height = (int)cinfo.output_height;
    int components = cinfo.output_components;
    unsigned char *pixels = malloc((size_t)width * (size_t)height * 4);
    unsigned char *row = malloc((size_t)width * (size_t)components);
    if (!pixels || !row) {
        fprintf(stderr, "error: out of memory\n");
        free(pixels);
        free(row);
        jpeg_destroy_decompress(&cinfo);
        fclose(fp);
        return 0;
    }

    while (cinfo.output_scanline < cinfo.output_height) {
        int y = (int)cinfo.output_scanline;
        JSAMPROW row_ptr = row;
        jpeg_read_scanlines(&cinfo, &row_ptr, 1);

        unsigned char *dst = pixels + (size_t)y * (size_t)width * 4;
        for (int x = 0; x < width; x++) {
            unsigned char r, g, b;
            if (components >= 3) {
                r = row[x * components + 0];
                g = row[x * components + 1];
                b = row[x * components + 2];
            } else {
                r = g = b = row[x];
            }
            dst[x * 4 + 0] = r;
            dst[x * 4 + 1] = g;
            dst[x * 4 + 2] = b;
            dst[x * 4 + 3] = 0xFF;
        }
    }

    free(row);
    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    fclose(fp);

    img->pixels = pixels;
    img->width = width;
    img->height = height;
    return 1;
}

/* Look at the file's magic bytes so a mislabelled .png/.jpg still loads. */
static int detect_format(const char *path)
{
    FILE *fp = fopen(path, "rb");
    if (!fp)
        return 0;

    unsigned char sig[8];
    size_t n = fread(sig, 1, sizeof sig, fp);
    fclose(fp);

    if (n >= 8 && png_sig_cmp(sig, 0, 8) == 0)
        return 1; /* PNG */
    if (n >= 3 && sig[0] == 0xFF && sig[1] == 0xD8 && sig[2] == 0xFF)
        return 2; /* JPEG */

    return 0;
}

static int load_image(const char *path, Image *img)
{
    switch (detect_format(path)) {
    case 1:
        return read_png(path, img);
    case 2:
        return read_jpeg(path, img);
    default:
        fprintf(stderr, "error: '%s' is neither PNG nor JPEG\n", path);
        return 0;
    }
}

/* ------------------------------------------------------------------ */
/* Playlist                                                            */
/* ------------------------------------------------------------------ */

static int is_image_name(const char *name)
{
    const char *ext = strrchr(name, '.');
    if (!ext)
        return 0;
    return strcasecmp(ext, ".png") == 0 ||
           strcasecmp(ext, ".jpg") == 0 ||
           strcasecmp(ext, ".jpeg") == 0;
}

static int cmp_paths(const void *a, const void *b)
{
    return strcasecmp(*(const char *const *)a, *(const char *const *)b);
}

static void playlist_add(Playlist *pl, const char *path)
{
    char **grown = realloc(pl->paths, sizeof(char *) * (size_t)(pl->count + 1));
    if (!grown)
        return;
    pl->paths = grown;
    char *copy = strdup(path);
    if (copy)
        pl->paths[pl->count++] = copy;
}

static void scan_dir(Playlist *pl, const char *dir)
{
    DIR *d = opendir(dir);
    if (!d) {
        fprintf(stderr, "error: cannot open directory '%s'\n", dir);
        return;
    }

    size_t dir_len = strlen(dir);
    int needs_slash = dir_len > 0 && dir[dir_len - 1] != '/';

    struct dirent *entry;
    while ((entry = readdir(d)) != NULL) {
        if (entry->d_name[0] == '.')
            continue;
        if (!is_image_name(entry->d_name))
            continue;

        char path[PATH_MAX];
        int n = snprintf(path, sizeof path, "%s%s%s", dir,
                         needs_slash ? "/" : "", entry->d_name);
        if (n < 0 || (size_t)n >= sizeof path)
            continue;

        struct stat st;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode))
            continue;

        playlist_add(pl, path);
    }
    closedir(d);

    if (pl->count > 1)
        qsort(pl->paths, (size_t)pl->count, sizeof(char *), cmp_paths);
}

/* ------------------------------------------------------------------ */
/* Texture + window helpers                                            */
/* ------------------------------------------------------------------ */

static GLuint upload_texture(const Image *img)
{
    GLint max_size = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max_size);
    if (max_size > 0 && (img->width > max_size || img->height > max_size)) {
        fprintf(stderr, "error: image %dx%d exceeds the GPU limit (%d)\n",
                img->width, img->height, (int)max_size);
        return 0;
    }

    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, img->width, img->height, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, img->pixels);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return tex;
}

static void update_title(void)
{
    const char *base = g_playlist.paths[g_playlist.index];
    const char *slash = strrchr(base, '/');
    if (slash)
        base = slash + 1;

    char title[PATH_MAX + 128];
    snprintf(title, sizeof title, "[%d/%d]  %s  (%dx%d)",
             g_playlist.index + 1, g_playlist.count, base, g_img_w, g_img_h);
    glfwSetWindowTitle(g_window, title);
}

/* Keep the current image on screen when the window changes size. */
static void fit_window_to_image(void)
{
    if (g_fullscreen)
        return;

    GLFWmonitor *monitor = glfwGetPrimaryMonitor();
    int mx = 0, my = 0, mw = 1280, mh = 720;
    if (monitor)
        glfwGetMonitorWorkarea(monitor, &mx, &my, &mw, &mh);

    double max_w = mw * 0.90;
    double max_h = mh * 0.90;
    double scale = fmin(1.0, fmin(max_w / g_img_w, max_h / g_img_h));

    int win_w = (int)(g_img_w * scale + 0.5);
    int win_h = (int)(g_img_h * scale + 0.5);
    if (win_w < 160) win_w = 160;
    if (win_h < 120) win_h = 120;

    glfwSetWindowSize(g_window, win_w, win_h);
    glfwSetWindowPos(g_window, mx + (mw - win_w) / 2, my + (mh - win_h) / 2);
}

/* Drop the current texture and show playlist[idx], moving by step on failure. */
static int show_index(int idx, int step)
{
    int n = g_playlist.count;
    if (n <= 0)
        return 0;
    if (step == 0)
        step = 1;

    for (int tries = 0; tries < n; tries++) {
        idx = ((idx % n) + n) % n;

        Image img = {0};
        if (load_image(g_playlist.paths[idx], &img)) {
            GLuint tex = upload_texture(&img);
            int w = img.width, h = img.height;
            free(img.pixels);

            if (tex) {
                if (g_texture)
                    glDeleteTextures(1, &g_texture);
                g_texture = tex;
                g_img_w = w;
                g_img_h = h;
                g_playlist.index = idx;
                g_zoom = 1.0f;
                g_pan_x = g_pan_y = 0.0f;
                fit_window_to_image();
                update_title();
                g_dirty = 1;
                return 1;
            }
        }
        fprintf(stderr, "warning: skipping '%s'\n", g_playlist.paths[idx]);
        idx += step;
    }

    fprintf(stderr, "error: no loadable images in playlist\n");
    return 0;
}

static void step_image(int delta)
{
    if (g_playlist.count <= 0)
        return;
    show_index(g_playlist.index + delta, delta < 0 ? -1 : 1);
}

static void zoom_by(float factor)
{
    g_zoom *= factor;
    if (g_zoom < 0.02f) g_zoom = 0.02f;
    if (g_zoom > 64.0f) g_zoom = 64.0f;
    g_dirty = 1;
}

static void zoom_actual_size(void)
{
    int fbw, fbh;
    glfwGetFramebufferSize(g_window, &fbw, &fbh);
    if (fbw <= 0 || fbh <= 0)
        return;
    float fit = fminf((float)fbw / g_img_w, (float)fbh / g_img_h);
    if (fit > 0.0f)
        g_zoom = 1.0f / fit;
    g_dirty = 1;
}

/* Scale in framebuffer pixels per image pixel. */
static float display_scale(int fbw, int fbh)
{
    float fit = fminf((float)fbw / g_img_w, (float)fbh / g_img_h);
    return fit * g_zoom;
}

/* Keep the image from being dragged away from the viewport. */
static void clamp_pan(void)
{
    int fbw, fbh;
    glfwGetFramebufferSize(g_window, &fbw, &fbh);
    if (fbw <= 0 || fbh <= 0)
        return;

    float scale = display_scale(fbw, fbh);
    float max_x = fmaxf(0.0f, (g_img_w * scale - (float)fbw) * 0.5f);
    float max_y = fmaxf(0.0f, (g_img_h * scale - (float)fbh) * 0.5f);

    if (g_pan_x < -max_x) g_pan_x = -max_x;
    if (g_pan_x > max_x) g_pan_x = max_x;
    if (g_pan_y < -max_y) g_pan_y = -max_y;
    if (g_pan_y > max_y) g_pan_y = max_y;
}

static void toggle_fullscreen(void)
{
    if (!g_fullscreen) {
        GLFWmonitor *monitor = glfwGetPrimaryMonitor();
        if (!monitor)
            return;
        const GLFWvidmode *mode = glfwGetVideoMode(monitor);
        if (!mode)
            return;

        glfwGetWindowPos(g_window, &g_saved_x, &g_saved_y);
        glfwGetWindowSize(g_window, &g_saved_w, &g_saved_h);
        glfwSetWindowMonitor(g_window, monitor, 0, 0, mode->width, mode->height,
                             mode->refreshRate);
        g_fullscreen = 1;
    } else {
        glfwSetWindowMonitor(g_window, NULL, g_saved_x, g_saved_y,
                             g_saved_w, g_saved_h, 0);
        g_fullscreen = 0;
    }
    g_zoom = 1.0f;
    g_pan_x = g_pan_y = 0.0f;
    g_dirty = 1;
}

/* ------------------------------------------------------------------ */
/* Rendering and input                                                 */
/* ------------------------------------------------------------------ */

static void draw(void)
{
    int fbw, fbh;
    glfwGetFramebufferSize(g_window, &fbw, &fbh);
    if (fbw <= 0 || fbh <= 0 || g_texture == 0)
        return;

    glViewport(0, 0, fbw, fbh);
    glClearColor(0.08f, 0.08f, 0.09f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    clamp_pan();

    float scale = display_scale(fbw, fbh);
    float disp_w = g_img_w * scale;
    float disp_h = g_img_h * scale;
    float x0 = ((float)fbw - disp_w) * 0.5f + g_pan_x;
    float y0 = ((float)fbh - disp_h) * 0.5f + g_pan_y;

    float left = 2.0f * x0 / (float)fbw - 1.0f;
    float right = 2.0f * (x0 + disp_w) / (float)fbw - 1.0f;
    float top = 1.0f - 2.0f * y0 / (float)fbh;
    float bottom = 1.0f - 2.0f * (y0 + disp_h) / (float)fbh;

    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(-1.0, 1.0, -1.0, 1.0, -1.0, 1.0);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();

    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, g_texture);
    glColor3f(1.0f, 1.0f, 1.0f);

    glBegin(GL_QUADS);
    glTexCoord2f(0.0f, 1.0f); glVertex2f(left,  bottom);
    glTexCoord2f(1.0f, 1.0f); glVertex2f(right, bottom);
    glTexCoord2f(1.0f, 0.0f); glVertex2f(right, top);
    glTexCoord2f(0.0f, 0.0f); glVertex2f(left,  top);
    glEnd();

    glDisable(GL_TEXTURE_2D);
}

static void key_callback(GLFWwindow *window, int key, int scancode, int action, int mods)
{
    (void)scancode;
    (void)mods;

    if (action != GLFW_PRESS && action != GLFW_REPEAT)
        return;

    switch (key) {
    case GLFW_KEY_ESCAPE:
    case GLFW_KEY_Q:
        glfwSetWindowShouldClose(window, GLFW_TRUE);
        break;
    case GLFW_KEY_RIGHT:
    case GLFW_KEY_DOWN:
    case GLFW_KEY_N:
    case GLFW_KEY_SPACE:
    case GLFW_KEY_PAGE_DOWN:
        step_image(1);
        break;
    case GLFW_KEY_LEFT:
    case GLFW_KEY_UP:
    case GLFW_KEY_P:
    case GLFW_KEY_BACKSPACE:
    case GLFW_KEY_PAGE_UP:
        step_image(-1);
        break;
    case GLFW_KEY_HOME:
        show_index(0, 1);
        break;
    case GLFW_KEY_END:
        show_index(g_playlist.count - 1, -1);
        break;
    case GLFW_KEY_0:
    case GLFW_KEY_KP_0:
        g_zoom = 1.0f;
        g_pan_x = g_pan_y = 0.0f;
        g_dirty = 1;
        break;
    case GLFW_KEY_1:
    case GLFW_KEY_KP_1:
        zoom_actual_size();
        break;
    case GLFW_KEY_EQUAL:
    case GLFW_KEY_KP_ADD:
        zoom_by(1.15f);
        break;
    case GLFW_KEY_MINUS:
    case GLFW_KEY_KP_SUBTRACT:
        zoom_by(1.0f / 1.15f);
        break;
    case GLFW_KEY_F:
    case GLFW_KEY_F11:
        toggle_fullscreen();
        break;
    default:
        break;
    }
}

static void scroll_callback(GLFWwindow *window, double xoffset, double yoffset)
{
    (void)window;
    (void)xoffset;
    if (yoffset > 0.0)
        zoom_by(1.15f);
    else if (yoffset < 0.0)
        zoom_by(1.0f / 1.15f);
}

static void window_redraw_callback(GLFWwindow *window)
{
    (void)window;
    g_dirty = 1;
}

static void mouse_button_callback(GLFWwindow *window, int button, int action, int mods)
{
    (void)mods;
    if (button != GLFW_MOUSE_BUTTON_LEFT && button != GLFW_MOUSE_BUTTON_MIDDLE)
        return;

    if (action == GLFW_PRESS) {
        glfwGetCursorPos(window, &g_drag_x, &g_drag_y);
        g_dragging = 1;
    } else if (action == GLFW_RELEASE) {
        g_dragging = 0;
    }
}

static void cursor_pos_callback(GLFWwindow *window, double x, double y)
{
    if (!g_dragging)
        return;

    int win_w, win_h, fbw, fbh;
    glfwGetWindowSize(window, &win_w, &win_h);
    glfwGetFramebufferSize(window, &fbw, &fbh);
    double sx = (win_w > 0) ? (double)fbw / (double)win_w : 1.0;
    double sy = (win_h > 0) ? (double)fbh / (double)win_h : 1.0;

    g_pan_x += (float)((x - g_drag_x) * sx);
    g_pan_y += (float)((y - g_drag_y) * sy);
    g_drag_x = x;
    g_drag_y = y;

    clamp_pan();
    g_dirty = 1;
}

/* ------------------------------------------------------------------ */

static void print_help(void)
{
    printf("keys: left/right or p/n = previous/next image, "
           "0 = fit, 1 = actual size, +/- or wheel = zoom, "
           "drag = pan, f/F11 = fullscreen, esc/q = quit\n");
}

int main(int argc, char **argv)
{
    const char *dir = ".";
    const char *start = NULL;
    char dir_buf[PATH_MAX] = "";

    if (argc > 1) {
        struct stat st;
        if (stat(argv[1], &st) == 0 && S_ISDIR(st.st_mode)) {
            dir = argv[1];
        } else {
            const char *slash = strrchr(argv[1], '/');
            if (slash) {
                size_t len = (size_t)(slash - argv[1]);
                if (len == 0)
                    len = 1; /* keep "/" for absolute paths at the root */
                if (len < sizeof dir_buf) {
                    memcpy(dir_buf, argv[1], len);
                    dir_buf[len] = '\0';
                    dir = dir_buf;
                }
                start = slash + 1;
            } else {
                start = argv[1];
            }
        }
    }

    scan_dir(&g_playlist, dir);
    if (g_playlist.count == 0) {
        fprintf(stderr, "error: no PNG/JPEG images found in '%s'\n", dir);
        return 1;
    }

    int start_index = 0;
    if (start) {
        const char *base = strrchr(start, '/');
        base = base ? base + 1 : start;
        for (int i = 0; i < g_playlist.count; i++) {
            const char *p = strrchr(g_playlist.paths[i], '/');
            p = p ? p + 1 : g_playlist.paths[i];
            if (strcmp(p, base) == 0) {
                start_index = i;
                break;
            }
        }
    }

    if (!glfwInit()) {
        fprintf(stderr, "error: glfwInit failed\n");
        return 1;
    }

    glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
    g_window = glfwCreateWindow(1000, 700, "Image Viewer", NULL, NULL);
    if (!g_window) {
        fprintf(stderr, "error: could not create window\n");
        glfwTerminate();
        return 1;
    }
    glfwMakeContextCurrent(g_window);
    glfwSwapInterval(1);

    glewExperimental = GL_TRUE;
    if (glewInit() != GLEW_OK) {
        fprintf(stderr, "error: glewInit failed\n");
        glfwDestroyWindow(g_window);
        glfwTerminate();
        return 1;
    }
    glGetError(); /* glewInit can leave a harmless error behind */

    glfwSetKeyCallback(g_window, key_callback);
    glfwSetScrollCallback(g_window, scroll_callback);
    glfwSetWindowRefreshCallback(g_window, window_redraw_callback);
    glfwSetMouseButtonCallback(g_window, mouse_button_callback);
    glfwSetCursorPosCallback(g_window, cursor_pos_callback);

    g_hand_cursor = glfwCreateStandardCursor(GLFW_HAND_CURSOR);
    if (g_hand_cursor)
        glfwSetCursor(g_window, g_hand_cursor);

    print_help();
    if (!show_index(start_index, 1)) {
        glfwDestroyWindow(g_window);
        glfwTerminate();
        return 1;
    }
    glfwShowWindow(g_window);

    while (!glfwWindowShouldClose(g_window)) {
        if (g_dirty) {
            draw();
            glfwSwapBuffers(g_window);
            g_dirty = 0;
        }
        glfwWaitEvents();
    }

    for (int i = 0; i < g_playlist.count; i++)
        free(g_playlist.paths[i]);
    free(g_playlist.paths);
    if (g_texture)
        glDeleteTextures(1, &g_texture);
    if (g_hand_cursor)
        glfwDestroyCursor(g_hand_cursor);
    glfwDestroyWindow(g_window);
    glfwTerminate();
    return 0;
}
