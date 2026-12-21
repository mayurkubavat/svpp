/// @file cli_studio_diagram.cpp
/// @brief `sv++ studio diagram` subcommand handlers (`arrow`, `ref-clock`, `fold`, `unfold`,
///        `group`, `causal`, `patch`, `clear`, `get`) (`apps/svpp`).

#include <fmt/format.h>
#include <yyjson.h>

#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cli_internal.hpp"
#include "cli_studio_internal.hpp"

namespace svpp::cli::studio_detail {

int HandleStudioDiagramCommand(uint16_t port, const std::vector<std::string_view>& pos) {
  if (pos.size() < 2) {
    fmt::print(stderr,
               "usage: sv++ studio diagram "
               "<arrow|ref-clock|fold|unfold|group|causal|patch|clear|get> ...\n");
    return static_cast<int>(svpp::ExitCode::kUsage);
  }
  const std::string_view sub = pos[1];
  if (sub == "get") {
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    const std::string body = BuildRpcBody("get_wave_diagram", doc, yyjson_mut_obj(doc));
    return EmitHttpResult(PostLoopbackJson(port, "/api/rpc", body));
  }
  if (sub == "clear") {
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* args = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, args, "op", "clear");
    const std::string body = BuildRpcBody("apply_wave_diagram", doc, args);
    return EmitHttpResult(PostLoopbackJson(port, "/api/rpc", body));
  }
  if (sub == "patch") {
    if (pos.size() < 3) {
      fmt::print(stderr, "usage: sv++ studio diagram patch '<json>' | --file <path.json>\n");
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    std::string raw_json(pos[2]);
    if (raw_json == "--file") {
      if (pos.size() < 4) {
        fmt::print(stderr, "usage: sv++ studio diagram patch --file <path.json>\n");
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      std::ifstream fin{std::string(pos[3])};
      if (!fin.is_open()) {
        fmt::print(stderr, "error: failed to read '{}'\n", pos[3]);
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      std::ostringstream ss;
      ss << fin.rdbuf();
      raw_json = ss.str();
    }
    yyjson_doc* pdoc = yyjson_read(raw_json.data(), raw_json.size(), 0);
    if (pdoc == nullptr || !yyjson_is_obj(yyjson_doc_get_root(pdoc))) {
      if (pdoc != nullptr) {
        yyjson_doc_free(pdoc);
      }
      fmt::print(stderr, "error: diagram patch must be a valid JSON object\n");
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* args = yyjson_val_mut_copy(doc, yyjson_doc_get_root(pdoc));
    yyjson_doc_free(pdoc);
    const std::string body = BuildRpcBody("apply_wave_diagram", doc, args);
    return EmitHttpResult(PostLoopbackJson(port, "/api/rpc", body));
  }
  if (sub == "causal") {
    if (pos.size() < 3 || (pos[2] != "on" && pos[2] != "off")) {
      fmt::print(stderr, "usage: sv++ studio diagram causal <on|off>\n");
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* args = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, args, "op", "merge");
    yyjson_mut_obj_add_bool(doc, args, "showCausalArrows", pos[2] == "on");
    const std::string body = BuildRpcBody("apply_wave_diagram", doc, args);
    return EmitHttpResult(PostLoopbackJson(port, "/api/rpc", body));
  }
  if (sub == "ref-clock") {
    if (pos.size() < 3) {
      fmt::print(stderr,
                 "usage: sv++ studio diagram ref-clock <sig|off> [--edge posedge|negedge]\n");
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    std::string_view edge = "posedge";
    for (size_t k = 3; k + 1 < pos.size(); ++k) {
      if (pos[k] == "--edge") {
        edge = pos[++k];
      }
    }
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* args = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, args, "op", "merge");
    if (pos[2] == "off" || pos[2] == "none" || pos[2] == "clear") {
      yyjson_mut_obj_add_null(doc, args, "refClock");
    } else {
      yyjson_mut_val* rc = yyjson_mut_obj(doc);
      yyjson_mut_obj_add_strncpy(doc, rc, "signal", pos[2].data(), pos[2].size());
      yyjson_mut_obj_add_strncpy(doc, rc, "edge", edge.data(), edge.size());
      yyjson_mut_obj_add_bool(doc, rc, "showEdgeArrows", true);
      yyjson_mut_obj_add_bool(doc, rc, "showCycleRuler", true);
      yyjson_mut_obj_add_val(doc, args, "refClock", rc);
    }
    const std::string body = BuildRpcBody("apply_wave_diagram", doc, args);
    return EmitHttpResult(PostLoopbackJson(port, "/api/rpc", body));
  }
  if (sub == "fold") {
    if (pos.size() < 3) {
      fmt::print(stderr, "usage: sv++ studio diagram fold <t0:t1> [--label L] [--id ID]\n");
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    const auto colon = pos[2].find(':');
    if (colon == std::string_view::npos) {
      fmt::print(stderr, "error: expected <t0:t1> range, got '{}'\n", pos[2]);
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    const auto t0 = ParseU64(pos[2].substr(0, colon));
    const auto t1 = ParseU64(pos[2].substr(colon + 1));
    if (!t0.has_value() || !t1.has_value()) {
      fmt::print(stderr, "error: invalid fold range '{}'\n", pos[2]);
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    std::string_view label;
    std::string id = fmt::format("fold-{}-{}", *t0, *t1);
    for (size_t k = 3; k + 1 < pos.size(); ++k) {
      if (pos[k] == "--label") {
        label = pos[++k];
      } else if (pos[k] == "--id") {
        id = std::string(pos[++k]);
      }
    }
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* args = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, args, "op", "merge");
    yyjson_mut_val* arr = yyjson_mut_arr(doc);
    yyjson_mut_val* f = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, f, "id", id.data(), id.size());
    yyjson_mut_obj_add_uint(doc, f, "tStart", *t0);
    yyjson_mut_obj_add_uint(doc, f, "tEnd", *t1);
    if (!label.empty()) {
      yyjson_mut_obj_add_strncpy(doc, f, "label", label.data(), label.size());
    }
    yyjson_mut_arr_append(arr, f);
    yyjson_mut_obj_add_val(doc, args, "timeFolds", arr);
    const std::string body = BuildRpcBody("apply_wave_diagram", doc, args);
    return EmitHttpResult(PostLoopbackJson(port, "/api/rpc", body));
  }
  if (sub == "unfold") {
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* args = yyjson_mut_obj(doc);
    if (pos.size() >= 3 && pos[2] != "all") {
      yyjson_mut_obj_add_str(doc, args, "op", "merge");
      yyjson_mut_val* arr = yyjson_mut_arr(doc);
      yyjson_mut_arr_add_strncpy(doc, arr, pos[2].data(), pos[2].size());
      yyjson_mut_obj_add_val(doc, args, "removeTimeFolds", arr);
    } else {
      yyjson_mut_obj_add_str(doc, args, "op", "merge");
      yyjson_mut_obj_add_val(doc, args, "removeTimeFolds", yyjson_mut_arr(doc));
      yyjson_mut_obj_add_val(doc, args, "timeFolds", yyjson_mut_arr(doc));
    }
    const std::string body = BuildRpcBody("apply_wave_diagram", doc, args);
    return EmitHttpResult(PostLoopbackJson(port, "/api/rpc", body));
  }
  if (sub == "arrow") {
    if (pos.size() < 4) {
      fmt::print(stderr,
                 "usage: sv++ studio diagram arrow <sig1@t1> <sig2@t2> [--style "
                 "spline|ortho|straight|span] [--label L] [--color C] [--id ID]\n");
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    auto parse_ep = [](std::string_view spec) -> std::optional<std::pair<std::string, uint64_t>> {
      const auto at = spec.rfind('@');
      if (at == std::string_view::npos || at == 0 || at + 1 >= spec.size()) {
        return std::nullopt;
      }
      const auto t = ParseU64(spec.substr(at + 1));
      if (!t.has_value()) {
        return std::nullopt;
      }
      return std::make_pair(std::string(spec.substr(0, at)), *t);
    };
    const auto ep1 = parse_ep(pos[2]);
    const auto ep2 = parse_ep(pos[3]);
    if (!ep1.has_value() || !ep2.has_value()) {
      fmt::print(stderr, "error: expected <signal@time> endpoints, got '{}' '{}'\n", pos[2],
                 pos[3]);
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    std::string_view style = "spline";
    std::string_view label;
    std::string_view color = "indigo";
    std::string id =
        fmt::format("rel-{}-{}-{}-{}", ep1->first, ep1->second, ep2->first, ep2->second);
    for (size_t k = 4; k + 1 < pos.size(); ++k) {
      if (pos[k] == "--style") {
        style = pos[++k];
      } else if (pos[k] == "--label") {
        label = pos[++k];
      } else if (pos[k] == "--color") {
        color = pos[++k];
      } else if (pos[k] == "--id") {
        id = std::string(pos[++k]);
      }
    }
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* args = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, args, "op", "merge");
    yyjson_mut_val* arr = yyjson_mut_arr(doc);
    yyjson_mut_val* r = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, r, "id", id.data(), id.size());
    yyjson_mut_obj_add_strncpy(doc, r, "fromSignal", ep1->first.data(), ep1->first.size());
    yyjson_mut_obj_add_uint(doc, r, "fromTime", ep1->second);
    yyjson_mut_obj_add_strncpy(doc, r, "toSignal", ep2->first.data(), ep2->first.size());
    yyjson_mut_obj_add_uint(doc, r, "toTime", ep2->second);
    yyjson_mut_obj_add_strncpy(doc, r, "style", style.data(), style.size());
    yyjson_mut_obj_add_strncpy(doc, r, "color", color.data(), color.size());
    yyjson_mut_obj_add_str(doc, r, "source", "mcp");
    if (!label.empty()) {
      yyjson_mut_obj_add_strncpy(doc, r, "label", label.data(), label.size());
    }
    yyjson_mut_arr_append(arr, r);
    yyjson_mut_obj_add_val(doc, args, "relations", arr);
    const std::string body = BuildRpcBody("apply_wave_diagram", doc, args);
    return EmitHttpResult(PostLoopbackJson(port, "/api/rpc", body));
  }
  if (sub == "group") {
    if (pos.size() < 4) {
      fmt::print(stderr,
                 "usage: sv++ studio diagram group <id> <name> [--parent P] [--signals s1,s2] "
                 "[--color C]\n");
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    const std::string_view gid = pos[2];
    const std::string_view gname = pos[3];
    std::string_view parent;
    std::string_view color;
    std::vector<std::string_view> sigs;
    for (size_t k = 4; k + 1 < pos.size(); ++k) {
      if (pos[k] == "--parent") {
        parent = pos[++k];
      } else if (pos[k] == "--color") {
        color = pos[++k];
      } else if (pos[k] == "--signals") {
        const std::string_view raw = pos[++k];
        size_t start = 0;
        while (start <= raw.size()) {
          const size_t comma = raw.find(',', start);
          const std::string_view item = raw.substr(
              start, comma == std::string_view::npos ? std::string_view::npos : comma - start);
          if (!item.empty()) {
            sigs.push_back(item);
          }
          if (comma == std::string_view::npos) {
            break;
          }
          start = comma + 1;
        }
      }
    }
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* args = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, args, "op", "merge");
    yyjson_mut_val* garr = yyjson_mut_arr(doc);
    yyjson_mut_val* g = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, g, "id", gid.data(), gid.size());
    yyjson_mut_obj_add_strncpy(doc, g, "name", gname.data(), gname.size());
    yyjson_mut_obj_add_bool(doc, g, "collapsed", false);
    if (!parent.empty()) {
      yyjson_mut_obj_add_strncpy(doc, g, "parentId", parent.data(), parent.size());
    }
    if (!color.empty()) {
      yyjson_mut_obj_add_strncpy(doc, g, "color", color.data(), color.size());
    }
    yyjson_mut_arr_append(garr, g);
    yyjson_mut_obj_add_val(doc, args, "groups", garr);
    if (!sigs.empty()) {
      yyjson_mut_val* sarr = yyjson_mut_arr(doc);
      yyjson_mut_val* cfgs = yyjson_mut_obj(doc);
      for (const std::string_view s : sigs) {
        yyjson_mut_arr_add_strncpy(doc, sarr, s.data(), s.size());
        yyjson_mut_val* sc = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_strncpy(doc, sc, "groupId", gid.data(), gid.size());
        if (!color.empty()) {
          yyjson_mut_obj_add_strncpy(doc, sc, "color", color.data(), color.size());
        }
        yyjson_mut_obj_add(cfgs, yyjson_mut_strncpy(doc, s.data(), s.size()), sc);
      }
      yyjson_mut_obj_add_val(doc, args, "signals", sarr);
      yyjson_mut_obj_add_val(doc, args, "signalConfigs", cfgs);
    }
    const std::string body = BuildRpcBody("apply_wave_diagram", doc, args);
    return EmitHttpResult(PostLoopbackJson(port, "/api/rpc", body));
  }
  fmt::print(stderr, "error: unknown 'sv++ studio diagram' subcommand '{}'\n", sub);
  return static_cast<int>(svpp::ExitCode::kUsage);
}

}  // namespace svpp::cli::studio_detail
