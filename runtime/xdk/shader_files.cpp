#include "xdk/shader_files.h"

#include <utility>

#include "gpu/recipes.h"
#include "xdk/layout.h"
#include "xdk/shader_containers.h"

namespace d3d {

size_t AddShaders(const std::vector<uint8_t>& bytes) {
    constexpr ContainerLayout kLayout = {
        XDK_Shader_Magic, XDK_Shader_Info, XDK_Shader_CodeSize, XDK_ShaderInfo_Code, XDK_ShaderInfo_CodeSize,
        XDK_ShaderInfo_ProgramControl, XDK_ShaderInfo_ContextMisc, XDK_ShaderInfo_Interpolators, XDK_PixelInfo_Inputs};
    static_assert(ContainerLayout::kNone == xdk::kUnknown);
    size_t found = 0;
    auto add = [&](ContainedShader&& s) {
        found++;
        if (s.vertex) gpu::Recipes::Shared().AddVertexSource(std::move(s.code));
        else gpu::Recipes::Shared().AddPixelSource(std::move(s.code), std::move(s.inputs), s.vpos);
    };
    EachPart(bytes, [&](const std::vector<uint8_t>& part) { EachContainer(part, kLayout, add); });
    return found;
}

}  // namespace d3d
