// tests/c6/test_p5_dual_coload.cpp: Fable P5 standing dual-compiler + preloaded shared libstdc++
// coload harness (stepSDK-plan §4.4, §6.6).
//
// For each of 4 isolated child processes ({RTLD_LOCAL, RTLD_GLOBAL} x {A->B, B->A}):
//   1. Preloads `libshared_cpp_preload.so` (bringing shared libstdc++.so.6 into the process FIRST).
//   2. Calls `logos_shared_preload_probe` (locale facets + exception throw/catch).
//   3. Loads two static-runtime C++ modules built by different compilers (GCC 15 & Clang 21).
//   4. Initializes both modules, dispatches calls (including OK and error paths), probes the
//      shared libstdc++ library again, and destroys both modules cleanly.
//
// On Windows a child is this program again, with the number of its case as one argument more. There are two cases, for the
// two orders: Windows binds an import to the library that it names, so there is no local and no global.
//
// `--one <lib> <mod> [state directory]` loads one module, starts it, calls it and ends it, in this process.
// `--one-idle <lib> <mod>` does so with a module without methods, which exports no dispatch and no free.
// `--rounds <n> <lib> <mod> <directory>`, on Windows, is for a module with a thread of its own: n times it copies the
// library, as core does for each start of a module, loads the copy, starts it, calls it, ends it and closes it. The copy's
// thread is there while the module runs, and none is left at the end.
#include <logos/sdk/gen/logos_runtime_control.hpp>
#include <logos_types.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <string>

#if defined(_WIN32)
#include <run_self.h>
#include <threads_of.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

using PreloadProbeFn = int (*)(int);
using NameFn = const char* (*)(void);
using InitFn = logos_result_t (*)(const logos_module_init_input_t*, logos_module_context_t**);
using DispatchFn = logos_result_t (*)(logos_module_context_t*, const char*, const uint8_t*, size_t, uint8_t**, size_t*);
using FreeFn = void (*)(void*);
using DestroyFn = void (*)(logos_module_context_t*);

// Minimal valid Runtime Control vtable + invocation_access + publish stub for direct ABI probing.
logos_result_t stub_rc_call(const logos_runtime_control_binding_t*, const char*, const uint8_t*, size_t, uint8_t**,
                            size_t*) {
    return logos_result_t{LOGOS_ERR_NOT_READY, nullptr, nullptr, 0};
}
void stub_rc_release_resp(const logos_runtime_control_binding_t*, uint8_t*, size_t) {}
logos_result_t stub_rc_subscribe(const logos_runtime_control_binding_t*, const char*, logos_event_handler_t, void*,
                                 logos_subscription_id_t*) {
    return logos_result_t{LOGOS_ERR_NOT_READY, nullptr, nullptr, 0};
}
logos_result_t stub_rc_unsubscribe(const logos_runtime_control_binding_t*, logos_subscription_id_t) {
    return logos_result_t{LOGOS_OK, nullptr, nullptr, 0};
}
logos_result_t stub_rc_materialize(const logos_runtime_control_binding_t*, const char*, const uint8_t[32],
                                   const uint8_t*, size_t, logos_route_handle_t*) {
    return logos_result_t{LOGOS_ERR_NOT_READY, nullptr, nullptr, 0};
}
logos_result_t stub_rc_connect(const logos_runtime_control_binding_t*, const uint8_t*, size_t, const uint8_t[32],
                               logos_runtime_control_binding_t*, uint64_t*) {
    return logos_result_t{LOGOS_ERR_NOT_READY, nullptr, nullptr, 0};
}
void stub_rc_release(logos_runtime_control_binding_t*) {}
logos_result_t stub_rc_prepare(const logos_runtime_control_binding_t*, const char*, const uint8_t*, size_t,
                               const logos_async_options_t*, const logos_async_callbacks_t*, logos_async_call_t*) {
    return logos_result_t{LOGOS_ERR_NOT_READY, nullptr, nullptr, 0};
}
logos_result_t stub_rc_obs_sub_end(const logos_runtime_control_binding_t*, logos_subscription_end_handler_t, void*) {
    return logos_result_t{LOGOS_OK, nullptr, nullptr, 0};
}

logos_runtime_control_vtable_t make_stub_rc_vtable() {
    logos_runtime_control_vtable_t v{};
    v.abi_version = LOGOS_RUNTIME_CONTROL_VTABLE_ABI_VERSION;
    v.struct_size = sizeof(logos_runtime_control_vtable_t);
    std::memcpy(v.schema_root, ::logos::sdk::gen::doc_logos_NS_runtime_control::document.root.data(), 32);
    v.call = &stub_rc_call;
    v.release_response = &stub_rc_release_resp;
    v.subscribe = &stub_rc_subscribe;
    v.unsubscribe = &stub_rc_unsubscribe;
    v.materialize_route = &stub_rc_materialize;
    v.connect_remote = &stub_rc_connect;
    v.release = &stub_rc_release;
    v.prepare_call = &stub_rc_prepare;
    v.observe_subscription_end = &stub_rc_obs_sub_end;
    return v;
}

const logos_runtime_control_vtable_t kStubRcVtable = make_stub_rc_vtable();

int g_dummy_state = 1;
const logos_runtime_control_binding_t kStubRc = {&kStubRcVtable, &g_dummy_state};

const logos_invocation_context_t* stub_current_inv(void*) { return nullptr; }
logos_error_code_t stub_publish(void*, const char*, const uint8_t*, size_t) { return LOGOS_OK; }

logos_module_init_input_t make_init_input(const char* state_dir) {
    logos_module_init_input_t inp{};
    inp.abi_version = LOGOS_MODULE_INIT_ABI_VERSION;
    inp.struct_size = sizeof(inp);
    inp.runtime_control = &kStubRc;
    inp.publish_user_data = &g_dummy_state;
    inp.publish = &stub_publish;
    inp.state_dir = state_dir;
    inp.configuration_cbor = nullptr;
    inp.configuration_cbor_len = 0;
    inp.invocation_access.state = &g_dummy_state;
    inp.invocation_access.current = &stub_current_inv;
    return inp;
}

struct LoadedModule {
    std::string mod;
    void* handle = nullptr;
    NameFn name = nullptr;
    InitFn init = nullptr;
    DispatchFn dispatch = nullptr;
    FreeFn free_fn = nullptr;
    DestroyFn destroy = nullptr;
    logos_module_context_t* ctx = nullptr;
};

template <class Fn>
bool load_sym(void* h, const std::string& sym, Fn& out) {
    void* p = dlsym(h, sym.c_str());
    if (p == nullptr) {
        std::fprintf(stderr, "FAIL: dlsym(%s): %s\n", sym.c_str(), dlerror());
        return false;
    }
    out = reinterpret_cast<Fn>(p);
    return true;
}

bool load_module(const char* path, const char* mod, int flags, LoadedModule& out, const char* state_dir = nullptr,
                 bool idle = false) {
    out.mod = mod;
    out.handle = dlopen(path, flags);
    if (out.handle == nullptr) {
        std::fprintf(stderr, "FAIL: dlopen(%s): %s\n", path, dlerror());
        return false;
    }
    const std::string pfx = std::string("logos_") + mod + "_MODULE_";
    if (!load_sym(out.handle, pfx + "name", out.name) || !load_sym(out.handle, pfx + "init", out.init) ||
        !load_sym(out.handle, pfx + "destroy", out.destroy)) {
        return false;
    }
    if (idle) {
        if (dlsym(out.handle, (pfx + "dispatch").c_str()) != nullptr ||
            dlsym(out.handle, (pfx + "free").c_str()) != nullptr) {
            std::fprintf(stderr, "FAIL: %s has no methods, and exports dispatch or free\n", mod);
            return false;
        }
    } else if (!load_sym(out.handle, pfx + "dispatch", out.dispatch) ||
               !load_sym(out.handle, pfx + "free", out.free_fn)) {
        return false;
    }
    const char* got = out.name();
    if (got == nullptr || std::strcmp(got, mod) != 0) {
        std::fprintf(stderr, "FAIL: name mismatch for %s: got %s\n", mod, got ? got : "(null)");
        return false;
    }
    const logos_module_init_input_t inp = make_init_input(state_dir);
    const logos_result_t r = out.init(&inp, &out.ctx);
    if (r.code != LOGOS_OK || out.ctx == nullptr) {
        std::fprintf(stderr, "FAIL: init(%s) returned code %d\n", mod, static_cast<int>(r.code));
        return false;
    }
    return true;
}

bool exercise_module(LoadedModule& m) {
    // 1. Dispatch reserved "schema" -> METHOD_NOT_FOUND on every module.
    {
        const uint8_t empty_map[1] = {0xa0};
        uint8_t* resp = nullptr;
        size_t resp_len = 0;
        const logos_result_t r = m.dispatch(m.ctx, "schema", empty_map, sizeof(empty_map), &resp, &resp_len);
        if (resp != nullptr) m.free_fn(resp);
        if (r.code != LOGOS_ERR_METHOD_NOT_FOUND) {
            std::fprintf(stderr, "FAIL: dispatch(%s, schema) expected METHOD_NOT_FOUND, got %d\n", m.mod.c_str(),
                         static_cast<int>(r.code));
            return false;
        }
    }
    // 2. For meter_module: exercise read(channel=1) -> OK and read(channel=13) -> MODULE_ERROR.
    if (m.mod == "meter_module") {
        // CBOR {"channel": 1}: a1 67 "channel" 01
        const uint8_t req1[] = {0xa1, 0x67, 'c', 'h', 'a', 'n', 'n', 'e', 'l', 0x01};
        uint8_t* resp = nullptr;
        size_t resp_len = 0;
        logos_result_t r = m.dispatch(m.ctx, "read", req1, sizeof(req1), &resp, &resp_len);
        if (r.code != LOGOS_OK || resp == nullptr || resp_len == 0) {
            std::fprintf(stderr, "FAIL: meter read(1) failed with code %d\n", static_cast<int>(r.code));
            if (resp != nullptr) m.free_fn(resp);
            return false;
        }
        m.free_fn(resp);

        const uint8_t req13[] = {0xa1, 0x67, 'c', 'h', 'a', 'n', 'n', 'e', 'l', 0x0d};
        resp = nullptr;
        resp_len = 0;
        r = m.dispatch(m.ctx, "read", req13, sizeof(req13), &resp, &resp_len);
        if (resp != nullptr) m.free_fn(resp);
        if (r.code != LOGOS_ERR_MODULE) {
            std::fprintf(stderr, "FAIL: meter read(13) expected MODULE_ERROR, got %d\n", static_cast<int>(r.code));
            return false;
        }
    }
    return true;
}

// One case, in a process of its own; its exit code.
int child_case(const char* label, int rtld_flag, const char* preload_path, const char* path1, const char* mod1,
               const char* path2, const char* mod2) {
    const int flags = RTLD_NOW | rtld_flag;
    void* hpre = dlopen(preload_path, flags);
    if (hpre == nullptr) {
        std::fprintf(stderr, "FAIL [%s]: dlopen preload %s: %s\n", label, preload_path, dlerror());
        return 1;
    }
    PreloadProbeFn probe = nullptr;
    if (!load_sym(hpre, "logos_shared_preload_probe", probe)) return 1;
    if (probe(41) != 42) {
        std::fprintf(stderr, "FAIL [%s]: preload probe before module load failed\n", label);
        return 1;
    }

    LoadedModule m1, m2;
    if (!load_module(path1, mod1, flags, m1)) return 1;
    if (!load_module(path2, mod2, flags, m2)) return 1;

    if (!exercise_module(m1) || !exercise_module(m2)) return 1;
    if (probe(99) != 100) {
        std::fprintf(stderr, "FAIL [%s]: preload probe while modules active failed\n", label);
        return 1;
    }

    m2.destroy(m2.ctx);
    m1.destroy(m1.ctx);

    if (probe(7) != 8) {
        std::fprintf(stderr, "FAIL [%s]: preload probe after destroy failed\n", label);
        return 1;
    }
    std::printf("[PASS] p5_coload[%s]: %s + %s (with shared libstdc++ preload)\n", label, mod1, mod2);
    std::fflush(stdout);
    return 0;
}

int one_module(const char* path, const char* mod, const char* state_dir, bool idle) {
    LoadedModule m;
    if (!load_module(path, mod, RTLD_NOW | RTLD_LOCAL, m, state_dir, idle)) return 1;
    if (!idle && !exercise_module(m)) return 1;
    m.destroy(m.ctx);
    std::printf("[PASS] one[%s]: loaded, started, %sended\n", mod, idle ? "" : "called, ");
    return 0;
}

#if defined(_WIN32)
int rounds(int n, const char* path, const char* mod, const std::string& dir) {
    for (int i = 1; i <= n; ++i) {
        const std::string copy = dir + "\\copy-" + std::to_string(i) + ".dll";
        if (CopyFileA(path, copy.c_str(), FALSE) == 0) {
            std::fprintf(stderr, "FAIL: copy %d: Windows error %lu\n", i, GetLastError());
            return 1;
        }
        LoadedModule m;
        if (!load_module(copy.c_str(), mod, RTLD_NOW | RTLD_LOCAL, m) || !exercise_module(m)) return 1;
        const int running = threads_of("\\copy-");
        if (running < 1) {
            std::fprintf(stderr, "FAIL: round %d: %d threads of the module while it runs\n", i, running);
            return 1;
        }
        m.destroy(m.ctx);
        if (dlclose(m.handle) != 0) {
            std::fprintf(stderr, "FAIL: close %d: %s\n", i, dlerror());
            return 1;
        }
    }
    int left = threads_of("\\copy-");
    for (int i = 0; i < 100 && left != 0; ++i) {
        Sleep(50);
        left = threads_of("\\copy-");
    }
    if (left != 0) {
        std::fprintf(stderr, "FAIL: %d threads of the copies after round %d\n", left, n);
        return 1;
    }
    std::printf("[PASS] rounds[%s]: %d copies loaded, started, called, ended and closed, no thread left\n", mod, n);
    return 0;
}

int run_cases(char** argv) {
    int failed = 0;
    for (const char* number : {"0", "1"}) {
        std::string args;
        for (int i = 1; i <= 5; ++i) args += '"' + std::string(argv[i]) + "\" ";
        const unsigned long code = run_self((args + number).c_str(), nullptr, 0);
        if (code != 0) {
            std::fprintf(stderr, "FAIL [case %s]: child exited with %#lx\n", number, code);
            failed = 1;
        }
    }
    return failed;
}
#else
int run_case(const char* label, int rtld_flag, const char* preload_path, const char* path1, const char* mod1,
             const char* path2, const char* mod2) {
    const pid_t pid = fork();
    if (pid < 0) {
        std::perror("fork");
        return 1;
    }
    if (pid == 0) _exit(child_case(label, rtld_flag, preload_path, path1, mod1, path2, mod2));
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) {
        std::perror("waitpid");
        return 1;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        std::fprintf(stderr, "FAIL [%s]: child exited abnormally (status=%d)\n", label, status);
        return 1;
    }
    return 0;
}
#endif

}  // namespace

int main(int argc, char** argv) {
    if ((argc == 4 || argc == 5) && std::strcmp(argv[1], "--one") == 0) {
        return one_module(argv[2], argv[3], argc == 5 ? argv[4] : nullptr, false);
    }
    if (argc == 4 && std::strcmp(argv[1], "--one-idle") == 0) return one_module(argv[2], argv[3], nullptr, true);
#if defined(_WIN32)
    if (argc == 6 && std::strcmp(argv[1], "--rounds") == 0) return rounds(std::atoi(argv[2]), argv[3], argv[4], argv[5]);
    if (argc == 7) {
        if (std::strcmp(argv[6], "0") == 0) return child_case("A->B", 0, argv[1], argv[2], argv[3], argv[4], argv[5]);
        return child_case("B->A", 0, argv[1], argv[4], argv[5], argv[2], argv[3]);
    }
#endif
    if (argc != 6) {
        std::fprintf(stderr, "usage: %s <preload.so> <libA.so> <modA> <libB.so> <modB>\n", argv[0]);
        return 2;
    }
#if defined(_WIN32)
    return run_cases(argv);
#else
    const char* preload = argv[1];
    const char* libA = argv[2];
    const char* modA = argv[3];
    const char* libB = argv[4];
    const char* modB = argv[5];

    if (run_case("RTLD_LOCAL A->B", RTLD_LOCAL, preload, libA, modA, libB, modB) != 0) return 1;
    if (run_case("RTLD_LOCAL B->A", RTLD_LOCAL, preload, libB, modB, libA, modA) != 0) return 1;
    if (run_case("RTLD_GLOBAL A->B", RTLD_GLOBAL, preload, libA, modA, libB, modB) != 0) return 1;
    if (run_case("RTLD_GLOBAL B->A", RTLD_GLOBAL, preload, libB, modB, libA, modA) != 0) return 1;
    return 0;
#endif
}
