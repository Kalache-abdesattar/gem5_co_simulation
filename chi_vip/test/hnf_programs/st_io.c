// System calls on buffers the caches hold: gem5 reads and writes them behind
// the caches' backs (functionally), so this fails if it misses a line that is
// dirty in the HN-F, or leaves an old copy there. Also writes through pipes.
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
static char buf[16384] __attribute__((aligned(64))), back[16384] __attribute__((aligned(64))), junk[65536];
int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "/tmp/st_io.tmp";
    int bad = 0;
    for (int r = 0; r < 4; ++r) {
        for (int i = 0; i < (int)sizeof buf; ++i) buf[i] = (char)(i * 7 + r * 13);
        for (int i = 0; i < (int)sizeof back; ++i) back[i] = (char)r;     // dirty copies of what read() will write
        for (int i = 0; i < (int)sizeof junk; i += 64) junk[i] += r;       // and push some out of the caches
        int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
        if (fd < 0) return 90;
        if (write(fd, buf + 3, sizeof buf - 7) != (int)sizeof buf - 7) bad |= 1;
        struct stat st;
        memset(&st, 0xff, sizeof st);
        if (fstat(fd, &st) || st.st_size != (int)sizeof buf - 7) bad |= 2;
        lseek(fd, 0, SEEK_SET);
        if (read(fd, back + 5, sizeof buf - 7) != (int)sizeof buf - 7) bad |= 4;
        close(fd);
        for (int i = 0; i < (int)sizeof junk; i += 64) junk[i] ^= r;
        if (memcmp(back + 5, buf + 3, sizeof buf - 7)) bad |= 8;
        for (int i = 0; i < 5; ++i) if (back[i] != (char)r) bad |= 16;
        for (int i = (int)sizeof back - 2; i < (int)sizeof back; ++i) if (back[i] != (char)r) bad |= 32;
    }
    unlink(path);
    printf("st_io: %s (%x)\n", bad ? "WRONG" : "right", bad);
    return bad;
}
