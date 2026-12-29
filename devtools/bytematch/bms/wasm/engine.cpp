#include "../../../../game/client/bms/rapidjson/document.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "bms_host.h"
#include "filesystem.h"
#include "tier1/KeyValues.h"
#include "tier1/fmtstr.h"
#include "tier1/utlbuffer.h"
#include "eiface.h"
#include "icvar.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "tier1/convar.h"
#include "tier1/interface.h"
#include "tier2/tier2.h"

namespace {
    // both game DLLs require the interface even when statistics are disabled.
    class LocalStats final : public IUploadGameStats {
    public:
        bool UploadGameStats(const char*, unsigned, unsigned, const void*) override {
            return false;
        }

        void InitConnection()                                              override {}
        void UpdateConnection()                                            override {}

        bool IsGameStatsLoggingEnabled()                                   override {
            return false;
        }

        void GetPseudoUniqueId(char* text, size_t capacity)                override {
            if(text && capacity) {
                text[0] = 0;
            }
        }

        bool IsCyberCafeUser()                                             override {
            return false;
        }

        bool IsHDREnabled()                                                override {
            return g_pMaterialSystemHardwareConfig && g_pMaterialSystemHardwareConfig->GetHDREnabled();
        }
    };
}

EXPOSE_SINGLE_INTERFACE(LocalStats, IUploadGameStats, INTERFACEVERSION_UPLOADGAMESTATS);

// apply an optional launch preset after reading the normal Source config.
// the host cannot provide arbitrary commands through the environment.
extern "C" const char* bms_video_config(void)                       {
    const char* preset = std::getenv("BMS_QUALITY");
    if(!preset) {
        return nullptr;
    }
    const int level = !std::strcmp(preset, "low") ? 0 : !std::strcmp(preset, "medium") ? 1 : !std::strcmp(preset, "high") ? 2 : !std::strcmp(preset, "max") ? 3 : !std::strcmp(preset, "steam") ? 4 : -1;
    if(level < 0) {
        return nullptr;
    }
    static constexpr struct {
        const char* name;
        int         values[5];
    } settings[] = {
        {"mat_vsync",                       {0, 0,   0,   0,   0}},
        {"mat_antialias",                   {0, 0,   0,   0,   0}},
        {"mat_picmip",                      {2, 1,   0,  -1,  -1}},
        {"mat_forceaniso",                  {1, 4,   8,  16,  16}},
        {"r_rootlod",                       {2, 1,   0,   0,   0}},
        {"mat_fxaa_enabled",                {0, 0,   1,   1,   1}},
        {"mat_hdr_level",                   {2, 2,   3,   3,   2}},
        {"mat_bumpmap",                     {0, 1,   1,   1,   1}},
        {"mat_specular",                    {0, 1,   1,   1,   1}},
        {"r_waterforceexpensive",           {0, 0,   1,   1,   1}},
        {"r_waterforcereflectentities",     {0, 0,   0,   1,   1}},
        {"cl_csm_enabled",                  {0, 0,   1,   1,   1}},
        {"cl_csm_qualitymode",              {0, 1,   2,   4,   2}},
        {"cl_csm_memoryusage",              {0, 0,   1,   2,   2}},
        {"nr_lights_quality",               {1, 2,   3,   5,   3}},
        {"nr_shadow_active",                {0, 0, 666, 666, 666}},
        {"nr_shadow_quality",               {0, 2,   3,   4,   4}},
        {"nr_shadow_res",                   {3, 2,   1,   0,   0}},
        {"nr_shadow_filter_quality",        {0, 0,   1,   2,   2}},
        {"nr_shadow_max_passes_per_frame",  {1, 4,  16,  24,  30}}
    };
    static char commands[768] = {};
    size_t      used          = {};
    for(const auto& item : settings) {
        const auto written = std::snprintf(commands + used, sizeof(commands) - used, "%s %d\n", item.name, item.values[level]);
        if(written < 0 || size_t(written) >= sizeof(commands) - used) {
            return nullptr;
        }
        used += size_t(written);
    }
    if(level == 4) {
        constexpr char effects[] = "fov_desired 90\nmat_trilinear 1\nmat_motion_blur_enabled 1\nmat_colorcorrection 1\nbms_lf_enabled 1\nmat_chromatic_damage_enable 1\nmat_geiger_noise_enable 1\n";
        if(sizeof(effects) > sizeof(commands) - used) {
            return nullptr;
        }
        std::memcpy(commands + used, effects, sizeof(effects));
    }
    return commands;
}

extern "C" void        bms_video_frame(float seconds, bool inLevel) {
    static const bool automatic = std::getenv("BMS_AUTO_QUALITY") != nullptr;
    if(!automatic) {
        return;
    }

    // average actual frame intervals. Limit the impact of a single upload or autosave.
    constexpr float    target          = 60.0f;
    constexpr float    ranges[]        = {0, 30, 16, 9, 6};
    constexpr unsigned forwardLighting = 3;
    constexpr unsigned lowest          = sizeof(ranges) / sizeof(*ranges) - 1;

    static float       elapsed = {};
    static unsigned    frames  = {};
    static unsigned    level   = {};
    static unsigned    slow    = {};
    static unsigned    fast    = {};
    unsigned           next    = level;
    if(!inLevel || seconds <= 0 || seconds > 0.25f) {
        elapsed = 0;
        frames  = 0;
        slow    = 0;
        fast    = 0;
        if(inLevel || !level) {
            return;
        }
        next = 0;
    } else {
        ++frames;
        elapsed += seconds < 0.05f ? seconds : 0.05f;
        if(elapsed < 0.5f) {
            return;
        }
        const float fps = frames / elapsed;
        elapsed = 0;
        frames  = 0;
        slow    = fps < target - 0.5f ? slow + 1 : 0;
        fast    = fps > target + 8.0f ? fast + 1 : 0;
        // react quickly to a large drop, but wait for sustained headroom before restoring detail.
        if(level < lowest && (slow >= 2 || fps < target * 0.75f)) {
            next = level + (level + 1 < lowest && fps < target * 0.65f ? 2 : 1);
        } else if(level && fast >= 16) {
            next = level - 1;
        } else {
            return;
        }
    }

    // only change inexpensive, non-archived controls. Reloading textures or shadow
    // targets here would block the frame that is already over budget.
    static struct {
        const char* name  = {};
        int         limit = {};
        int         saved = {};
    } options[] = {
        {"cl_csm_shadows",                  0},
        {"nr_shadow_max_passes_per_frame",  2},
        {"r_shadowmaxrendered",             8},
        {"r_waterforceexpensive",           0},
        {"r_waterforcereflectentities",     0},
        {"cl_detaildist",                 600},
        {"cl_detailfade",                 200}
    };
    if(!level || !next) {
        for(auto& option : options) {
            if(auto* var = g_pCVar->FindVar(option.name)) {
                if(!level) {
                    option.saved = var->GetInt();
                }
                if(option.saved > option.limit && (!level || var->GetInt() == option.limit)) {
                    var->SetValue(next ? option.limit : option.saved);
                }
            }
        }
    }
    slow                = 0;
    fast                = 0;
    level               = next;
    bms_prop_range      = ranges[level];
    bms_simple_lighting = level >= forwardLighting;
}

// the current VPKs provide chapter metadata for the newer frontend in JSON.
// expose those exact chapters to the existing VGUI campaign parser.
bool BmsReadCampaign(IFileSystem* files, KeyValues* campaign) {
    CUtlBuffer bytes;
    if(!files->ReadFile("campaigns/blackmesa.json", "GAME", bytes, 1 << 20) || bytes.TellPut() < 2) {
        return false;
    }
    rapidjson::Document json;
    json.Parse(static_cast<const char*>(bytes.Base()), bytes.TellPut());
    if(!json.IsObject() || !json.HasMember("title") || !json["title"].IsString() || !json.HasMember("chapters") || !json["chapters"].IsArray()) {
        return false;
    }
    const auto& chapters = json["chapters"];
    if(!chapters.Size() || chapters.Size() > 128) {
        return false;
    }
    campaign->SetString("name", "BlackMesa");
    campaign->SetString("version", "1");
    campaign->SetString("DisplayTitle", json["title"].GetString());
    auto* mode = campaign->FindKey("modes/singleplayer", true);
    for(unsigned i = 0; i < chapters.Size(); ++i) {
        const auto& value = chapters[i];
        if(!value.IsObject() || !value.HasMember("levelName") || !value["levelName"].IsString() || !value.HasMember("title") || !value["title"].IsString()) {
            return false;
        }
        const auto& level = value["levelName"];
        const auto* name  = level.GetString();
        if(!level.GetStringLength() || level.GetStringLength() >= MAX_PATH || std::strspn(name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != level.GetStringLength()) {
            return false;
        }
        auto* chapter = mode->FindKey(CFmtStr("%u", i + 1), true);
        chapter->SetString("map", name);
        chapter->SetString("DisplayName", value["title"].GetString());
        if(value.HasMember("imageSource") && value["imageSource"].IsString()) {
            constexpr char prefix[] = "image://game/";
            const char*    path     = value["imageSource"].GetString();
            if(!std::strncmp(path, prefix, sizeof(prefix) - 1) && !std::strstr(path, "..")) {
                chapter->SetString("image", path + sizeof(prefix) - 1);
            }
        }
    }
    return true;
}
