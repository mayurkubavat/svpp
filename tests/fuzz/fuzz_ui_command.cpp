#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>

#include "studio_controller.hpp"
#include "svpp/base/ui.hpp"

namespace {

constexpr std::array<std::string_view, 11> kSafeRpcMethods = {
    "apply_ui_command",  "get_waveform_window", "run_inspect_state", "run_active_driver_cone",
    "run_find_x_origin", "run_wave_window",     "get_source_file",   "get_workspace_summary",
    "get_ui_state",      "get_ollama_status",   "cancel_ollama_job",
};

svpp::studio::StudioController& SharedController() {
  static std::unique_ptr<svpp::studio::StudioController> ctrl;
  static uint64_t execs = 0;
  if (ctrl == nullptr || (execs % 1024u) == 0u) {
    ctrl = std::make_unique<svpp::studio::StudioController>(std::nullopt, 0);
    (void)ctrl->LoadDemo("x-origin");
  }
  ++execs;
  return *ctrl;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  if (size > 16384u) {
    return 0;
  }

  const std::string_view input(reinterpret_cast<const char*>(data), size);

  if (auto cmd = svpp::UiCommandFromJson(input); cmd.has_value()) {
    (void)svpp::UiCommandToJson(*cmd);
    svpp::HeadlessUiBridge bridge;
    (void)bridge.Apply(*cmd);
  }

  if (auto state = svpp::UiState::FromJson(input); state.has_value()) {
    (void)state->ToJson();
  }

  svpp::studio::StudioController& ctrl = SharedController();
  (void)ctrl.ApplyUiCommandJson(input);

  const size_t idx = (size > 0u) ? (static_cast<size_t>(data[0]) % kSafeRpcMethods.size()) : 0u;
  (void)ctrl.DispatchRpc(kSafeRpcMethods[idx], input);

  return 0;
}
