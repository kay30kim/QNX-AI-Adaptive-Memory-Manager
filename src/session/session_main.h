/* Keep the two portable session executables' arguments in UTF-8 on Windows. */
#ifndef SESSION_MAIN_H
#define SESSION_MAIN_H
#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#include <stdlib.h>
static int session_main(int (*run)(int, char **), int argc, char **argv) {
    (void)argv;
    wchar_t **wide = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!wide)
        return 1;
    char **utf8 = calloc((size_t)argc + 1, sizeof *utf8);
    int ready = utf8 != NULL;
    for (int i = 0; ready && i < argc; ++i) {
        int n = WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, NULL, 0, NULL, NULL);
        utf8[i] = n > 0 ? malloc((size_t)n) : NULL;
        ready = utf8[i] && WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, utf8[i], n, NULL, NULL);
    }
    LocalFree(wide);
    int result = ready ? run(argc, utf8) : 1;
    if (utf8) {
        for (int i = 0; i < argc; ++i)
            free(utf8[i]);
        free(utf8);
    }
    return result;
}
#else
static int session_main(int (*run)(int, char **), int argc, char **argv) {
    return run(argc, argv);
}
#endif
#endif
