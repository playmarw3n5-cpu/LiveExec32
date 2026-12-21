#include "LC32DebugLog.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#ifndef LC32_TEST_EXPECT_CACHE_ENABLED
#error Define LC32_TEST_EXPECT_CACHE_ENABLED for this test.
#endif
#ifndef LC32_TEST_EXPECT_SEMWAIT_ENABLED
#error Define LC32_TEST_EXPECT_SEMWAIT_ENABLED for this test.
#endif

#if LC32_CACHE_DIAGNOSTICS != LC32_TEST_EXPECT_CACHE_ENABLED
#error Unexpected cache diagnostics default or override.
#endif
#if LC32_SEMWAIT_DIAGNOSTICS != LC32_TEST_EXPECT_SEMWAIT_ENABLED
#error Unexpected semwait diagnostics default or override.
#endif

int main(void) {
    FILE *capture = tmpfile();
    if (capture == NULL) {
        perror("tmpfile");
        return 1;
    }
    fflush(stderr);
    const int savedStderr = dup(STDERR_FILENO);
    if (savedStderr < 0) {
        perror("dup");
        fclose(capture);
        return 1;
    }
    if (dup2(fileno(capture), STDERR_FILENO) < 0) {
        perror("dup2");
        close(savedStderr);
        fclose(capture);
        return 1;
    }

    int cacheArgumentCalls = 0;
    int semwaitArgumentCalls = 0;
    int branches = 0;

    if (capture != NULL)
        LC32_CACHE_DIAG_PRINTF(
            "cache argument=%d\n", ++cacheArgumentCalls);
    else
        branches = -100;

    if (capture != NULL)
        LC32_SEMWAIT_DIAG_PRINTF(
            "semwait argument=%d\n", ++semwaitArgumentCalls);
    else
        branches = -100;

    if (capture == NULL)
        LC32_CACHE_DIAG_PRINTF("unreachable\n");
    else
        ++branches;

    if (capture == NULL)
        LC32_SEMWAIT_DIAG_PRINTF("unreachable\n");
    else
        ++branches;

    fflush(stderr);
    const int restoreResult = dup2(savedStderr, STDERR_FILENO);
    close(savedStderr);
    if (restoreResult < 0) {
        perror("restore stderr");
        fclose(capture);
        return 1;
    }

    const int expectedCache = LC32_TEST_EXPECT_CACHE_ENABLED;
    const int expectedSemwait = LC32_TEST_EXPECT_SEMWAIT_ENABLED;
    if (cacheArgumentCalls != expectedCache ||
            semwaitArgumentCalls != expectedSemwait ||
            branches != 2) {
        fprintf(stderr,
            "FAIL: cache diagnostics argument evaluation or if/else\n");
        fclose(capture);
        return 1;
    }

    if (fseek(capture, 0, SEEK_SET) != 0) {
        perror("fseek");
        fclose(capture);
        return 1;
    }
    char output[160] = {0};
    const size_t length = fread(output, 1, sizeof(output) - 1, capture);
    const char *expectedOutput =
        expectedCache && expectedSemwait ?
            "LC32_CACHE_DIAG cache argument=1\n"
            "LC32_SEMWAIT_DIAG semwait argument=1\n" :
        expectedCache ?
            "LC32_CACHE_DIAG cache argument=1\n" :
        expectedSemwait ?
            "LC32_SEMWAIT_DIAG semwait argument=1\n" : "";
    const int failed = ferror(capture) ||
        length != strlen(expectedOutput) ||
        strcmp(output, expectedOutput) != 0;
    fclose(capture);
    if (failed) {
        fprintf(stderr, "FAIL: unexpected cache diagnostics output\n");
        return 1;
    }

    printf("PASS: cache diagnostics cache=%d semwait=%d\n",
        expectedCache, expectedSemwait);
    return 0;
}
