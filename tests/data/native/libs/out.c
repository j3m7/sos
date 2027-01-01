// What a program can't do to its libraries, whose code others run too: -DOUT=... chooses. Each is stopped, or says "held".
#include "../../../../sdk/start/sos.h"
#include "one.h"
#include "two.h"

static int refused(int number, int a, int b, int c, int d) { return sos_call(number, a, b, c, d) == -SOS_EFAULT; }

int main(int argc, char **argv) {
    (void)argc, (void)argv;
    int r = two_twice(1);
    unsigned code = *(volatile unsigned *)one_add & ~3u, constant = (unsigned)one_names[0] & ~3u;
    if (r != 12)
        return 1;
#if OUT == 1                            // writes the library's code
    *(volatile unsigned *)code = 0;
#elif OUT == 2                          // ... its constants
    *(volatile unsigned *)constant = 0;
#elif OUT == 3                          // runs its data
    one_count = 0x47702000;
    __asm__ volatile("bx %0" : : "r"((unsigned)&one_count | 1));
#else                                   // has SOS write there
    int bad = 0;
    for (int i = 0; i < 2; i++) {
        int at = i ? (int)constant : (int)code;
        bad |= !refused(SOS_CALL_READ, 0, at, 4, 0) || !refused(SOS_CALL_TIME, at, 0, 0, 0) || !refused(SOS_CALL_HEAP, at, 0, 0, 0)
            || !refused(SOS_CALL_GETCWD, at, 4, 0, 0);
        bad |= sos_call(SOS_CALL_WRITE, 77, at, 4, 0) != -SOS_EBADF;       // it may give them to be read
    }
    write(1, bad ? "GOT OUT\n" : "held\n", bad ? 8 : 5);
    return bad;
#endif
    return 2;
}
