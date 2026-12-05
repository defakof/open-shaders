#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>

namespace NativePBR::DummyTextures
{
    enum class Use { Protected, Lighting, Water };
    enum class Kind { None, White, Normal, Black, Cube };

    inline constexpr uint32_t kNoSlot=UINT32_MAX, kUnmappedNormalSlot=UINT32_MAX-1u;
    inline constexpr std::string_view kPrefix="textures/communityshaders/nativepbr/dummy_";

    inline std::string Canonical(std::string_view path)
    {
        if(path.empty() || path.size()>1024) return {};
        std::string s(path);
        for(char& c:s) {
            if(c=='\\') c='/';
            else if(c>='A'&&c<='Z') c=char(c-'A'+'a');
        }
        if(s.starts_with("data/")) s.erase(0,5);
        if(s.starts_with('/') || s.find(':')!=std::string::npos || s.find("../")!=std::string::npos) return {};
        if(!s.starts_with("textures/")) s.insert(0,"textures/");
        if(!s.ends_with(".dds")) return {};
        return s;
    }

    inline bool IsDummy(std::string_view path)
    {
        // Cheap check on the hot draw path: accept engine slash/case
        // variations without allocating a temporary canonical string.
        const auto starts=[](std::string_view text,std::string_view prefix) {
            if(text.size()<prefix.size()) return false;
            for(size_t i=0;i<prefix.size();++i) {
                char c=text[i];
                if(c=='\\') c='/';
                else if(c>='A'&&c<='Z') c=char(c-'A'+'a');
                if(c!=prefix[i]) return false;
            }
            return true;
        };
        if(starts(path,"data/")) path.remove_prefix(5);
        return starts(path,kPrefix) || starts(path,kPrefix.substr(9));
    }

    inline bool ProtectedPath(std::string_view canonical)
    {
        // Material-local ownership is the primary guard. Also preserve
        // lighting materials used for UI, sky and conventional spell/FX assets.
        for(auto prefix:{"textures/interface/","textures/menus/","textures/sky/","textures/effects/",
            "textures/particles/","textures/magic/","textures/decals/","textures/splatter/"})
            if(canonical.starts_with(prefix)) return true;
        return false;
    }

    inline bool ProtectedModelPath(std::string_view source)
    {
        std::string path(source);
        for(char& c:path) {
            if(c=='\\') c='/';
            else if(c>='A'&&c<='Z') c=char(c-'A'+'a');
        }
        for(auto part:{"effects/","particles/","magic/","decals/","interface/","menus/","sky/","worldmap","mapmenu"})
            if(path.find(part)!=std::string::npos) return true;
        return false;
    }

    inline Kind Select(Use use,std::string_view canonical,uint32_t slot,bool cube,bool heightMap=false)
    {
        if(use==Use::Protected || canonical.empty() || canonical.starts_with(kPrefix) ||
            (use==Use::Lighting && ProtectedPath(canonical))) return Kind::None;
        if(cube) return Kind::Cube;
        if(use==Use::Water || slot==1 || slot==kUnmappedNormalSlot) return Kind::Normal;
        if(heightMap || slot==4) return Kind::Black;
        return Kind::White;
    }

    inline const char* Asset(Kind kind)
    {
        switch(kind) {
        case Kind::White: return "textures\\communityshaders\\nativepbr\\dummy_white.dds";
        case Kind::Normal: return "textures\\communityshaders\\nativepbr\\dummy_normal.dds";
        case Kind::Black: return "textures\\communityshaders\\nativepbr\\dummy_black.dds";
        case Kind::Cube: return "textures\\communityshaders\\nativepbr\\dummy_cube.dds";
        default: return nullptr;
        }
    }

    inline bool RequestOriginal(Use use,Kind kind) { return use==Use::Lighting && kind!=Kind::None; }
}
