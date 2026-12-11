/* Native QNX advisor checks. Provider modes are test fixtures, never real AI. */
#define main supervisor_program_main
#include "../src/supervisor/memgov_supervisor.c"
#undef main

static unsigned checks;
static const char *answer = "{\"hypothesis\":\"Test fixture, not model output\",\"cause\":\"unexplained\","
    "\"confidence\":70,\"probes\":[],\"rules\":[\"when level >= low then note cooldown 60\"]}";

static void check(int ok, const char *what) {
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) exit(1);
    ++checks;
}

static int valid(const char *json) {
    mj_tok t[1024];
    mj_doc d;
    return mj_parse(&d, json, strlen(json), t, 1024) > 0 && ai_validate_answer(&d);
}

static int fixture(const char *mode) {
    if (!strcmp(mode, "silent")) {
        FILE *pidfile = fopen("/testdata/advisor-provider.pid", "w");
        if (pidfile) { fprintf(pidfile, "%ld", (long)getpid()); fclose(pidfile); }
        signal(SIGTERM, SIG_IGN);
        for (;;) mgu_sleep_ms(100);
    }
    char input[4096];
    size_t used = fread(input, 1, sizeof input - 1, stdin);
    input[used] = 0;
    if (!strcmp(mode, "bad")) puts("{\"confidence\":true}");
    else if (!strcmp(mode, "flood")) { for (int i = 0; i < 1100000; ++i) putchar('x'); }
    else if (!strcmp(mode, "curl")) {
        if (!strstr(input, "https://api.openai.com/v1/responses") || !strstr(input, "Bearer fixture-key")) return 2;
        char output[4096];
        mw_buf w;
        mw_init(&w, output, sizeof output);
        mw(&w, "{\"status\":\"completed\",\"output\":[{\"type\":\"message\",\"content\":[{\"type\":\"output_text\",\"text\":");
        mw_str(&w, answer);
        mw(&w, "}]}]}\n@@http 200\n");
        fputs(output, stdout);
    } else puts(answer);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "--provider")) return fixture(argv[2]);
    if (!strcmp(argv[0], "curl") || strstr(argv[0], "/curl")) return fixture("curl");
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGPIPE, SIG_IGN);
    cfg_defaults();
    snprintf(cfg.kb_dir, sizeof cfg.kb_dir, "/testdata/advisor-unit");
    mkdir(cfg.kb_dir, 0700);
    check(valid(answer), "advisor accepts the bounded response contract");
    const char *bad[] = {
        "{}",
        "{\"hypothesis\":\"x\",\"cause\":\"unexplained\",\"confidence\":true,\"probes\":[],\"rules\":[]}",
        "{\"hypothesis\":\"x\",\"cause\":\"unexplained\",\"confidence\":70.5,\"probes\":[],\"rules\":[]}",
        "{\"hypothesis\":\"x\",\"cause\":\"unexplained\",\"confidence\":7e1,\"probes\":[],\"rules\":[]}",
        "{\"hypothesis\":\"x\",\"cause\":\"unexplained\",\"confidence\":101,\"probes\":[],\"rules\":[]}",
        "{\"hypothesis\":\"x\",\"cause\":\"unexplained\",\"confidence\":70,\"probes\":null,\"rules\":[]}",
        "{\"hypothesis\":\"x\",\"cause\":\"unexplained\",\"confidence\":70,\"probes\":[],\"rules\":{}}",
        "{\"hypothesis\":\"x\",\"cause\":\"unexplained\",\"confidence\":70,\"probes\":[],\"rules\":[1]}",
        "{\"hypothesis\":\"x\",\"cause\":\"unexplained\",\"confidence\":70,\"probes\":[],\"rules\":[\"a\",\"b\",\"c\"]}",
        "{\"hypothesis\":\"x\",\"cause\":\"unexplained\",\"confidence\":70,\"confidence\":80,\"rules\":[]}",
        "{\"hypothesis\":\"x\",\"cause\":\"unexplained\",\"confidence\":70,\"probes\":[],\"rules\":[],\"command\":\"anything\"}",
        "{\"hypothesis\":\"x\",\"cause\":\"made_up\",\"confidence\":70,\"probes\":[],\"rules\":[]}",
        "{\"hypothesis\":\"x\",\"cause\":\"unexplained\",\"confidence\":70,\"probes\":[{\"probe\":\"shell\",\"glob\":\"*\",\"seconds\":1}],\"rules\":[]}",
        "{\"hypothesis\":\"x\",\"cause\":\"unexplained\",\"confidence\":70,\"probes\":[{\"probe\":\"heap\",\"glob\":\"app;command\",\"seconds\":1}],\"rules\":[]}",
        "{\"hypothesis\":\"x\",\"cause\":\"unexplained\",\"confidence\":70,\"probes\":[{\"probe\":\"heap\",\"glob\":\"app\",\"seconds\":41}],\"rules\":[]}",
        "{\"hypothesis\":\"x\",\"cause\":\"unexplained\",\"confidence\":70,\"probes\":[],\"rules\":[\"when\\u0000hidden\"]}",
        "{\"hypothesis\":\"x\",\"cause\":\"unexplained\",\"confidence\":70,\"probes\":[{\"probe\":\"heap\",\"glob\":\"app\\u0080\",\"seconds\":1}],\"rules\":[]}",
        "{\"hypothesis\":\"\\q\",\"cause\":\"unexplained\",\"confidence\":70,\"probes\":[],\"rules\":[]}"
    };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; ++i) check(!valid(bad[i]), "invalid advisor document rejected before actions");
    char error[96];
    char *result = openai_extract("{\"status\":\"incomplete\",\"output\":[]}", error, sizeof error);
    check(!result, "incomplete API response rejected");
    result = openai_extract("{\"status\":\"completed\",\"output\":[{\"type\":\"message\",\"content\":[{\"type\":\"refusal\"}]}]}", error, sizeof error);
    check(!result, "API refusal rejected");

    note_seen("critical-app", MG_CRITICAL, 0);
    note_seen("protected-app", MG_NORMAL, 1);
    note_seen("unmanaged-app", MG_UNMANAGED, 0);
    const char *unsafe[] = {"when level >= low then freeze(critical-app)", "when level >= low then freeze(protected-app)",
                            "when level >= low then freeze(unmanaged-app)", "when level >= low then run(shell)"};
    for (size_t i = 0; i < sizeof unsafe / sizeof *unsafe; ++i) {
        cand_t candidate = {0};
        snprintf(candidate.id, sizeof candidate.id, "unsafe");
        snprintf(candidate.body, sizeof candidate.body, "%s", unsafe[i]);
        candidate.version = 1; candidate.origin = MGR_O_AI;
        check(!verify_candidate(&candidate), "AI cannot bypass rule grammar or protected targets");
    }
    cand_t *safe = cand_add("safe-ai", MGR_O_AI, "when level >= low then note cooldown 60", 1);
    check(safe && safe->state == C_SHADOW, "valid AI rule starts in shadow mode");
    promote_check(safe);
    check(safe->state == C_SHADOW, "AI rule cannot activate without measured shadow evidence");
    safe->tp = 1; safe->fa = 1; promote_check(safe);
    check(safe->state == C_SHADOW, "false alarm blocks AI rule promotion");
    safe->fa = 0; promote_check(safe);
    check(safe->state == C_ACTIVE, "AI rule promotes only after its configured evidence checks");

    cfg.ai_timeout_s = 1; /* Shorter only in this native unit test. */
    snprintf(cfg.ai_command, sizeof cfg.ai_command, "/proc/boot/memgov-advisor-test --provider good");
    result = provider_command("{}", error, sizeof error);
    check(result && valid(result), "local provider completes a native C exchange"); free(result);
    snprintf(cfg.ai_command, sizeof cfg.ai_command, "/proc/boot/memgov-advisor-test --provider silent");
    char *large = malloc(262144); memset(large, 'x', 262143); large[262143] = 0;
    uint64_t start = mgu_now_ms();
    result = provider_command(large, error, sizeof error); free(large);
    check(!result && strstr(error, "timeout") && mgu_now_ms() - start < 4500, "unread stdin cannot hang the QNX advisor worker");
    char pidtext[32];
    check(mgu_read_file("/testdata/advisor-provider.pid", pidtext, sizeof pidtext) > 0 && kill((pid_t)strtol(pidtext, NULL, 10), 0) != 0,
          "timed-out provider is reaped");
    snprintf(cfg.ai_command, sizeof cfg.ai_command, "/proc/boot/memgov-advisor-test --provider flood");
    result = provider_command("{}", error, sizeof error);
    check(!result, "oversized output rejected");
    snprintf(cfg.ai_command, sizeof cfg.ai_command, "/proc/boot/memgov-advisor-test --provider good");
    result = provider_command("{}", error, sizeof error);
    check(result && valid(result), "provider can recover after timeout"); free(result);

    unlink("/testdata/advisor-provider.pid");
    cfg.ai_timeout_s = 30;
    snprintf(cfg.ai_provider, sizeof cfg.ai_provider, "command");
    snprintf(cfg.ai_command, sizeof cfg.ai_command, "/proc/boot/memgov-advisor-test --provider silent");
    ai_init();
    ai_gate("{}", 123, "shutdown-fixture", "unexplained", 0, 1);
    start = mgu_now_ms();
    while (access("/testdata/advisor-provider.pid", F_OK) != 0 && mgu_now_ms() - start < 3000) mgu_sleep_ms(20);
    check(mgu_read_file("/testdata/advisor-provider.pid", pidtext, sizeof pidtext) > 0, "asynchronous provider starts independently");
    start = mgu_now_ms();
    ai_shutdown();
    check(mgu_now_ms() - start < 4500 && kill((pid_t)strtol(pidtext, NULL, 10), 0) != 0,
          "shutdown cancels and reaps a running provider");
    stop_flag = 0;
    cfg.ai_timeout_s = 1;

    unsetenv("OPENAI_API_KEY");
    result = provider_openai("{}", error, sizeof error);
    check(!result && strstr(error, "not set"), "missing API key produces a bounded error");
    setenv("OPENAI_API_KEY", "invalid\rkey", 1);
    result = provider_openai("{}", error, sizeof error);
    check(!result && strstr(error, "invalid"), "API header injection rejected");
    setenv("OPENAI_API_KEY", "fixture-key", 1);
    setenv("PATH", "/proc/boot:/bin:/usr/bin", 1);
    char request[8192];
    snprintf(request, sizeof request, "{\"input\":\"Test fixture\",\"schema\":%s}", ai_schema());
    result = provider_openai(request, error, sizeof error);
    check(result && valid(result), "OpenAI provider handles a mocked Responses exchange without network"); free(result);
    check(access("/testdata/advisor-unit/ai-request.json", F_OK) != 0, "temporary API request removed");
    unsetenv("OPENAI_API_KEY");
    printf("ADVISOR_PASS checks=%u\n", checks);
    return 0;
}
