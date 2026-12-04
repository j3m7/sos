// The Fortify build itself (tests/CMakeLists.txt, SOS_TEST_FORTIFY): a copy that runs past one
// struct field into the next, and an index past a field's array, must each stop the program.
// Both stay inside one object, so ASan's build doesn't see them; this one must. Built only with
// SOS_TEST_FORTIFY. Each case runs in a child; its stderr is kept apart and read back.

#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "test.h"

#if !defined(_FORTIFY_SOURCE) || _FORTIFY_SOURCE < 3
#error "test_fortify needs -D_FORTIFY_SOURCE=3 (SOS_TEST_FORTIFY)"
#endif

struct two_fields {
    char first[8];
    char second[8];
};

// From outside the compiler's view, so the overflow is found as the program runs, not at build.
static const char *volatile long_text = "twelve chars";
static volatile int past_end = 8;

// Runs body() in a child: how the child ended (its signal, or 1000 + its exit status) and the
// start of what it wrote on stderr.
static int child_end(void (*body)(void), char *err, size_t errlen) {
    FILE *tmp = tmpfile();
    err[0] = '\0';
    if (!tmp)
        return -1;
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        dup2(fileno(tmp), STDERR_FILENO);
        body();
        _exit(0);                       // got through: nothing stopped it
    }
    int status = 0;
    if (pid < 0 || waitpid(pid, &status, 0) != pid) {
        fclose(tmp);
        return -1;
    }
    rewind(tmp);
    size_t n = fread(err, 1, errlen - 1, tmp);
    err[n] = '\0';
    fclose(tmp);
    return WIFSIGNALED(status) ? WTERMSIG(status) : 1000 + WEXITSTATUS(status);
}

static struct two_fields target;

static void strcpy_past_the_field(void) {
    strcpy(target.first, long_text);    // 13 bytes into an 8-byte field, all inside target
}

static void index_past_the_field(void) {
    target.first[past_end] = 'x';       // first[8] is second[0]
}

// glibc's checked strcpy knows the field is 8 bytes (_FORTIFY_SOURCE=3, the field's own size).
TEST(strcpy_into_the_next_field_aborts) {
    char err[256];
    CHECK_EQ(child_end(strcpy_past_the_field, err, sizeof(err)), SIGABRT);
    CHECK(strstr(err, "buffer overflow detected"));
}

// -fsanitize=bounds with -fno-sanitize-recover: GCC's UBSan reports and exits with status 1.
TEST(index_into_the_next_field_stops) {
    char err[256];
    CHECK_EQ(child_end(index_past_the_field, err, sizeof(err)), 1000 + 1);
    CHECK(strstr(err, "index 8 out of bounds"));
}

TEST_MAIN(
    RUN(strcpy_into_the_next_field_aborts);
    RUN(index_into_the_next_field_stops);
)
