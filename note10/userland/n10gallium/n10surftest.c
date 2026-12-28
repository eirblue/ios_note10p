/* v681 (GPU design 67.1 item 1): a surface texture made and released, over the mock kernel. Without the object list entry the release
 * crashes. "S done" is the pass. */
#include <stdio.h>
#include "n10g.h"

int main(void)
{
    void *keep, *s;

    for (int i = 0; i < 2; i++) {
        if (!(s = n10g_surface(5, 80, 64, 64))) {
            printf("S surface %d refused\n", i);
            return 1;
        }
        n10g_release(s);
    }
    keep = n10g_texture(80, 64, 64, 1);
    s = n10g_surface(6, 80, 64, 64);
    if (!keep || !s) {
        printf("S create refused\n");
        return 1;
    }
    n10g_release(s);
    n10g_release(keep);
    printf("S done\n");
    return 0;
}
