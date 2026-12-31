#include "xdk/shader_files.h"

#include <utility>

#include "gpu/compiler.h"
#include "xdk/layout.h"
#include "xdk/shader_containers.h"

namespace d3d {

void AddShaders(const std::vector<uint8_t>& bytes, gpu::GameShaders& shaders) {
    constexpr ContainerLayout kLayout = {XDK_Shader_Magic, XDK_Shader_Info, XDK_Shader_CodeSize, XDK_ShaderInfo_Code,
                                         XDK_ShaderInfo_CodeSize};
    static_assert(ContainerLayout::kNone == xdk::kUnknown);
    EachPart(bytes, [&](const std::vector<uint8_t>& part) {
        EachContainer(part, kLayout, [&](ContainedShader&& s) {
            uint64_t hash = gpu::Hash64(s.code.data(), s.code.size() * 4);
            shaders.try_emplace(hash, std::move(s.code));
        });
    });
}

}  // namespace d3d
