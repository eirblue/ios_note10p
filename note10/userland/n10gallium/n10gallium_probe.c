/* R2b's link probe (GPU design 35.2): Mesa's panfrost screen and one context over the libdrm stand-in. No drawing (R2c). */
#include <stdio.h>
#include <string.h>
#include <xf86drm.h>
#include "compiler/glsl_types.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "util/driconf.h"
#include "util/macros.h"
#include "util/xmlconfig.h"
#include "gallium/drivers/panfrost/pan_public.h"

static const driOptionDescription options[] = {
#include "gallium/drivers/panfrost/driinfo_panfrost.h"
};

int main(void)
{
    driOptionCache info, cache;
    memset(&info, 0, sizeof(info));
    memset(&cache, 0, sizeof(cache));
    int fd = n10_drm_open();
    if (fd < 0) {
        printf("G open failed\n");
        return 1;
    }
    glsl_type_singleton_init_or_ref();
    driParseOptionInfo(&info, options, ARRAY_SIZE(options));
    const struct pipe_screen_config config = { .options = &cache, .options_info = &info };
    struct pipe_screen *screen = panfrost_create_screen(fd, &config, NULL);
    if (!screen) {
        printf("G screen failed\n");
        return 1;
    }
    struct pipe_context *ctx = screen->context_create(screen, NULL, 0);
    if (!ctx) {
        printf("G context failed\n");
        return 1;
    }
    printf("G screen=%s ctx=1 jobs=%u st=%u\n", screen->get_name(screen), n10_drm_jobs, n10_drm_last_status);
    ctx->destroy(ctx);
    screen->destroy(screen);
    driDestroyOptionCache(&cache);
    driDestroyOptionInfo(&info);
    glsl_type_singleton_decref();
    printf("G done\n");
    return 0;
}
