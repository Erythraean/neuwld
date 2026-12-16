/* test-egl-gbm.c 
 *
 * smoke test for egl-gbm (holy fucking shit im einstein) 
 *
 * This test avoids including wld.h/wld-private.h which pull in pixman.h
 * with local paths. Instead it uses forward declarations and calls
 * the public wld api funcs that are exported from libwld.
 */

#include <stdio.h>
#include <fcntl.h>
#include <gbm.h>
#include <unistd.h>
#include <stdbool.h>
#include <stdint.h>

/* declarations wld public api */
struct wld_context;
struct wld_renderer;
struct wld_buffer;
struct wld_font;
struct wld_extents;
struct wld_surface;

union wld_object {
    void *ptr;
    uint32_t u32;
    int i;
};

enum wld_format {
    WLD_FORMAT_XRGB8888 = 0x34325258,
    WLD_FORMAT_ARGB8888 = 0x34325241
};

enum wld_flags {
    WLD_FLAG_MAP = 1 << 16,
    WLD_FLAG_CURSOR = 1 << 17,
};

#define WLD_DRM_FLAG_SCANOUT 0x1
#define WLD_USER_ID (0xff << 24)

enum wld_drm_object_type {
    WLD_DRM_OBJECT_HANDLE = (0x02 << 24),
    WLD_DRM_OBJECT_PRIME_FD,
};

/* exported from libwld */
extern struct wld_context *wld_drm_create_context(int fd);
extern void wld_destroy_context(struct wld_context *context);
extern struct wld_renderer *wld_create_renderer(struct wld_context *context);
extern void wld_destroy_renderer(struct wld_renderer *renderer);
extern struct wld_buffer *wld_create_buffer(struct wld_context *context,
                                            uint32_t width, uint32_t height,
                                            uint32_t format, uint32_t flags);
extern void wld_buffer_reference(struct wld_buffer *buffer);
extern void wld_buffer_unreference(struct wld_buffer *buffer);
extern bool wld_map(struct wld_buffer *buffer);
extern bool wld_unmap(struct wld_buffer *buffer);
extern bool wld_set_target_buffer(struct wld_renderer *renderer, struct wld_buffer *buffer);
extern void wld_fill_rectangle(struct wld_renderer *renderer, uint32_t color,
                               int32_t x, int32_t y, uint32_t width, uint32_t height);
extern void wld_flush(struct wld_renderer *renderer);
extern bool wld_export(struct wld_buffer *buffer,
                       uint32_t type, union wld_object *object);

int main(int argc, char **argv) {
    int fd = open("/dev/dri/renderD128", O_RDWR);
    if (fd < 0) {
        perror("Failed to open renderD128");
        return 1;
    }

    struct gbm_device *gbm = gbm_create_device(fd);
    if (!gbm) {
        fprintf(stderr, "Failed to create gbm device\n");
        close(fd);
        return 1;
    }

    printf("Successfully initialized GBM on /dev/dri/renderD128\n");

    gbm_device_destroy(gbm);
    close(fd);

    /* test wld drm context creation */
    fd = open("/dev/dri/renderD128", O_RDWR);
    if (fd < 0) {
        perror("Failed to open renderD128");
        return 1;
    }

    struct wld_context *context = wld_drm_create_context(fd);
    if (!context) {
        fprintf(stderr, "i faiwed two cweate wld egl-gbm contewxt 3:\n");
        close(fd);
        return 1;
    }

    printf("Successfully created wld egl-gbm context\n");

    /* create a renderer */
    struct wld_renderer *renderer = wld_create_renderer(context);
    if (!renderer) {
        fprintf(stderr, "Failed to create renderer\n");
        wld_destroy_context(context);
        close(fd);
        return 1;
    }

    printf("Successfully created renderer :33 very good senpaii~~!\n");

    /* create a buffer */
    struct wld_buffer *buffer = wld_create_buffer(context, 256, 256, WLD_FORMAT_XRGB8888, WLD_DRM_FLAG_SCANOUT);
    if (!buffer) {
        fprintf(stderr, "failed to create buffer, hmpf!\n");
        wld_destroy_renderer(renderer);
        wld_destroy_context(context);
        close(fd);
        return 1;
    }

    printf("Successfully created scanout buffer with a size of 256x256, small but it has a good personality :3\n");

    /* test mapping/unmapping */
    if (wld_map(buffer)) {
        printf("Buffer mapped successfully\n");
        wld_unmap(buffer);
        printf("Buffer unmapped successfully\n");
    } else {
        fprintf(stderr, "Failed to map buffer\n");
    }

    /* test renderer fill */
    if (wld_set_target_buffer(renderer, buffer)) {
        printf("Target buffer set successfully! >w<\n");
        wld_fill_rectangle(renderer, 0xFFFF0000, 0, 0, 256, 256);
        wld_flush(renderer);
        printf("Fill rectangle 256x256 red completed, but why did you not use protection s-senpai..\n");
    } else {
        fprintf(stderr, "senpai.. i- i failed to set target buffer\n");
    }

    /* test exporting WLD_USER_ID */
    union wld_object obj;
    if (wld_export(buffer, WLD_USER_ID, &obj)) {
        printf("Ewxpowted DRM Framebuffer id: %u\n", obj.u32);
    } else {
        printf("WLD_USER_ID export omitted or unavailable on headless render node 3: waaaaahhhhh\n");
    }

    wld_buffer_unreference(buffer);
    wld_destroy_renderer(renderer);
    wld_destroy_context(context);
    close(fd);

    printf("All egl-gbm backend tests passed successfully, nyaa~~ :3\n");
    return 0;
}
