// Absolum Nintendo Switch Edition (0100A83022A22000):
// Siglo / FNA3D on NVN; shaders from romfs:/shaders.nx.bin translated on-demand via libspirvharness.so
// and cached under <data_root>/spirv/; audio via Wwise (nn::audio AudioOut); videos via Theorafile.
#include <cstdlib>
#include <cstring>
#include <string>

#include <nx/game.h>
#include <nx/runtime.h>

#include "game_image.h"

namespace nx {

const game::Info game::kInfo = {"absolum", "Absolum", 0x0100A83022A22000ull, "io.github.absolumrecomp",
                                "private/absolum", 0x1000000 /* main.npdm SystemResourceSize = 16 MiB */};

namespace {

void glslc_fail(CPU& c) {
    log("absolum: %s called: run-time shader compilation is not supported", hle_current_name());
    c.x[0] = 0;
}

void noop_zero(CPU& c) { c.x[0] = 0; }

// Copy every fputs line into the log (assertion messages), then forward to the real one.
void fputs_logged(CPU& c) {
    static const uint64_t real = find_symbol("fputs");
    const char* s = reinterpret_cast<const char*>(c.x[0]);
    if (s) {
        std::string line(s, strnlen(s, 1024));
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
        log("[guest fputs] %s", line.c_str());
    }
    if (real) call(c, real);
    else c.x[0] = 0;
}

// Disable nn::mem::StandardAllocator's thread-local heap cache to avoid cross-thread TlsHeapCache corruption.
void std_alloc_init(CPU& c) {
    static const uint64_t real = find_symbol("_ZN2nn3mem17StandardAllocator10InitializeEPvmb");
    c.x[3] = 0;
    if (real) call(c, real);
}

void set_default_env(const char* name, const char* value) {
#if defined(_WIN32)
    if (!std::getenv(name)) _putenv_s(name, value);
#else
    setenv(name, value, 0);
#endif
}

}  // namespace

NX_HLE("fputs", fputs_logged);
NX_HLE("_ZN2nn3mem17StandardAllocator10InitializeEPvmb", std_alloc_init);

NX_HLE("glslcInitialize", glslc_fail);
NX_HLE("glslcCompile", glslc_fail);
NX_HLE("glslcCompilePreSpecialized", glslc_fail);
NX_HLE("glslcCompileSpecialized", glslc_fail);
NX_HLE("glslcFinalize", noop_zero);
NX_HLE("glslcSetAllocator", noop_zero);
NX_HLE("glslcGetDefaultOptions", noop_zero);
NX_HLE("glslcGetVersion", noop_zero);

void game::after_init() {
    if (const nxi::GameImage* img = game_image()) {
        std::string exefs_list;
        for (const auto& [name, data] : img->exefs()) {
            if (!exefs_list.empty()) exefs_list += ", ";
            exefs_list += name + "(" + std::to_string(data.size()) + ")";
        }
        std::string romfs_top;
        for (const auto& [name, entry] : img->list("")) {
            if (!romfs_top.empty()) romfs_top += ", ";
            romfs_top += name + (entry.dir ? "/" : "");
        }
        log("absolum: ExeFS: [%s]", exefs_list.c_str());
        log("absolum: RomFS top: [%s]", romfs_top.c_str());
        auto npdm_it = img->exefs().find("main.npdm");
        if (npdm_it != img->exefs().end() && npdm_it->second.size() >= 0x80) {
            const uint8_t* p = npdm_it->second.data();
            uint32_t sys_res = uint32_t(p[0x14]) | (uint32_t(p[0x15]) << 8) |
                               (uint32_t(p[0x16]) << 16) | (uint32_t(p[0x17]) << 24);
            log("absolum: main.npdm SystemResourceSize=0x%x (%u MiB)", sys_res, sys_res >> 20);
        }
    }
    set_default_env("NX_JIT_SHADERS", "1");
    set_default_env("NX_ORIGIN_MODE", "0");
    set_default_env("NX_BUFFER_CACHE", "1");
    set_default_env("NX_GPU_COMPUTE_BUFFERS", "1");
    set_default_env("NX_IMAGE_STORAGE", "0");
    set_default_env("NX_D24S8", "1");
    set_default_env("NX_OPTIMAL_LAYOUTS", "1");
    set_default_env("NX_DONT_CARE_FULLSCREEN", "1");
    set_default_env("NX_FP16_FS", "0");
    set_default_env("NX_REPLAY_THREAD", "1");
    set_default_env("NX_REPLAY_AHEAD", "2");
    set_default_env("NX_SYNC_SUBMIT", "0");
    set_default_env("NX_FRAMESKIP", "1");
    set_default_env("NX_FRAMESKIP_MAX", "1");
    set_default_env("NX_FRAMESKIP_THRESHOLD_MS", "8");
    set_default_env("NX_SKIP_COMPUTE_WARM", "0");
    set_default_env("NX_WB_MAX_KB", "768");
    set_default_env("NX_FULL_RENDER_AREA", "1");
    set_default_env("NX_PASS_BARRIER_NARROW", "1");
    set_default_env("NX_SUBMIT_CHUNK_DRAWS", "0");
    set_default_env("NX_PIPELINED", "4");
    set_default_env("NX_UPLOAD_RING_MB", "64");
}

void game::renderer_start() {}
void game::first_frame() {}

}  // namespace nx
