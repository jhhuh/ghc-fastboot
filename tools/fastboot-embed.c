#include <stdio.h>
#include <stdlib.h>

#include "fastboot.h"

/* Usage: fastboot-embed <executable> <snapshot> [output]
 * If output is omitted, creates <executable>.fastboot */
int main(int argc, char *argv[]) {
    if (argc < 3) {
        fprintf(stderr, "usage: fastboot-embed <executable> <snapshot>\n");
        return 1;
    }

    const char *exe_path  = argv[1];
    const char *snap_path = argv[2];

    int ret = fastboot_embed(exe_path, snap_path);
    if (ret != 0) {
        fprintf(stderr, "fastboot-embed: failed\n");
        return 1;
    }

    return 0;
}
