#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "native.h"
unsigned long native_vsyncs;
void sa1_chord(void *pad) { (void)pad; }
int native_hook_pads(void) { return 0; }
void native_hook_pad_scan(void *pad) { (void)pad; }
void native_hook_pad_scanned(void) {}
void __real_pad_scan(void) {}
void __wrap_pad_scan(void);
static unsigned int calls;
static int more(char *line, uint32_t bytes)
{
    static const char *lines[] = {"30 2 0 127", "40 0 0 0",
                                  "40 2 0 0", "50 0 0 0"};
    if (calls == 4) { calls++; return 0; }
    snprintf(line, bytes, "%s", lines[calls++]);
    return 1;
}
static void script(const char *text)
{
    char path[] = "/tmp/sa3ds-pad-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    FILE *out = fdopen(fd, "w");
    assert(out != NULL);
    fputs(text, out);
    fclose(out);
    native_keys_open(path);
    unlink(path);
}
int main(void)
{
    struct native_pad pad = {0};
    native_pad_record(&pad);
    script("0 0 0 0\n10 4 0 -127\n20 0 0 0\n");
    __wrap_pad_scan(); assert(pad.on == 0);
    native_vsyncs = 10; __wrap_pad_scan();
    assert(pad.on == 4 && pad.press == 4 && pad.y1 == -127);
    native_vsyncs = 20; __wrap_pad_scan();
    assert(pad.on == 0 && pad.release == 4);
    native_keys_more = more;
    script("0 0 0 0\n30 0 0 0\n");
    native_vsyncs = 30; __wrap_pad_scan();
    assert(calls == 2 && pad.on == 2 && pad.press == 2 && pad.y1 == 127);
    native_vsyncs = 39; __wrap_pad_scan();
    assert(calls == 2 && pad.on == 2 && pad.press == 0);
    native_vsyncs = 40; __wrap_pad_scan();
    assert(calls == 4 && pad.on == 2 && pad.press == 0 && pad.release == 0);
    native_vsyncs = 50; __wrap_pad_scan();
    assert(calls == 5 && pad.on == 0 && pad.release == 2);
    /* "keyclock frames": the frames' vsyncs move the script, and the vsyncs
     * as they pass don't. the reader keeps its last line's vsync, 50, across
     * scripts, so this one's lines come after it */
    native_keys_more = NULL;
    native_keys_by_frame = 1;
    script("0 0 0 0\n60 4 0 0\n70 0 0 0\n");
    native_vsyncs = 1000; native_frame_vsyncs = 58; __wrap_pad_scan();
    assert(pad.on == 0);
    native_frame_vsyncs = 60; __wrap_pad_scan();
    assert(pad.on == 4 && pad.press == 4);
    native_vsyncs = 2000; native_frame_vsyncs = 69; __wrap_pad_scan();
    assert(pad.on == 4 && pad.press == 0);
    native_frame_vsyncs = 70; __wrap_pad_scan();
    assert(pad.on == 0 && pad.release == 4);
    native_keys_by_frame = 0;
    puts("pad scripts: ordinary EOF, continued input, press/release and the frame clock match");
    return 0;
}
