#pragma once

#include <string>
#include <string_view>

namespace c_hat {

// `--eh` 取值解析结果。宿主平台由调用方显式传入，便于在 Windows 构建上
// 用单测覆盖非 Windows 构建的分支（显式 --eh=seh 必须报错）。
struct EhModelResolution {
  bool useSeh = false;
  std::string error; // 非空：向用户展示的报错信息（调用方返回退出码 1）
};

inline EhModelResolution resolveEhModel(std::string_view ehModel, bool runJIT,
                                        bool hostIsWindows) {
  EhModelResolution result;
  if (ehModel == "seh") {
    result.useSeh = true;
  } else if (ehModel == "setjmp") {
    result.useSeh = false;
  } else if (ehModel == "auto") {
    // 原生产物由 PE 加载器自动注册 .pdata，Windows 上默认走 SEH 真栈展开；
    // JIT 无法注册 .pdata，只能继续用 setjmp。
    result.useSeh = hostIsWindows && !runJIT;
  } else {
    result.error = "Error: --eh 取值为 auto、setjmp 或 seh，收到 '" +
                   std::string(ehModel) + "'";
    return result;
  }
  if (result.useSeh) {
    if (runJIT) {
      result.useSeh = false;
      result.error = "Error: --eh=seh 需要原生产物；JIT 无法注册 .pdata，"
                     "请去掉 --run 或改用 --eh=setjmp";
    } else if (!hostIsWindows) {
      result.useSeh = false;
      result.error =
          "Error: --eh=seh 只支持 Windows x64（__C_specific_handler）";
    }
  }
  return result;
}

} // namespace c_hat