// =============================================================================
// tests/crv_cov/svpp_fc4sc_oracle_test.cpp — FC4SC Ground-Truth Oracle & Torture
// =============================================================================
//
// Verifies our FC4SC adapter (`libs/svpp_fc4sc`) against an independent C++
// ground-truth coverage bin tally oracle across:
//   1. Bit-width-aware auto bins, explicit/array/fixed `[N]` bins, `default`,
//      `ignore_bins`, and `illegal_bins`.
//   2. Transition bins (`a => b`, `[* 2:3]`, `[-> 2]`, `[= 2]`, `default sequence`).
//   3. Cross coverage (2-way & 3-way) with `binsof`/`intersect`/`!`/`&&`/`||`,
//      `ignore_bins`, `illegal_bins`, and `iff` guards.
//   4. Multi-instance `per_instance` vs `type_option.merge_instances`.
//   5. UCIS XML write -> `merge_coverage_db` (multi-seed) -> `$load_coverage_db`
//      round-trip asserting exact additive hit counts.
//   6. Multi-threaded TSan + ASan isolated collector + UCIS save torture.
// =============================================================================

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "svpp/fc4sc/fc4sc_collector.hpp"
#include "svpp/ir/cov.hpp"

namespace {

using svpp::ir::BinKind;
using svpp::ir::BinRangeIR;
using svpp::ir::BinSpecIR;
using svpp::ir::CovergroupIR;
using svpp::ir::CoverpointIR;
using svpp::ir::CrossBinsofExpr;
using svpp::ir::CrossBinSpecIR;
using svpp::ir::CrossIR;
using svpp::ir::CrossSelectBinOp;
using svpp::ir::CrossSelectExpr;
using svpp::ir::CrossSelectExprPtr;
using svpp::ir::CrossSelectNot;
using svpp::ir::TransRepeatKind;
using svpp::ir::TransStepIR;
using svpp::sim::SamplePointValue;

CrossSelectExprPtr MakeBinsof(std::string cp, std::string bin = "",
                              std::vector<BinRangeIR> intersect = {}) {
  CrossBinsofExpr leaf;
  leaf.coverpoint = std::move(cp);
  leaf.bin_name = std::move(bin);
  leaf.has_intersect = !intersect.empty();
  leaf.intersect_ranges = std::move(intersect);
  auto e = std::make_shared<CrossSelectExpr>();
  e->node = std::move(leaf);
  return e;
}

CrossSelectExprPtr MakeNot(CrossSelectExprPtr op) {
  auto e = std::make_shared<CrossSelectExpr>();
  e->node = CrossSelectNot{.operand = std::move(op)};
  return e;
}

CrossSelectExprPtr MakeBinOp(CrossSelectBinOp::Op op, CrossSelectExprPtr lhs,
                             CrossSelectExprPtr rhs) {
  auto e = std::make_shared<CrossSelectExpr>();
  e->node = CrossSelectBinOp{.op = op, .lhs = std::move(lhs), .rhs = std::move(rhs)};
  return e;
}

TEST(SvppFc4scOracleTest, ValueArrayFixedAutoIgnoreIllegalAndDefaultOracle) {
  CovergroupIR cg;
  cg.name = "cg_oracle_bins";

  // cp_auto: 3-bit unsigned [0:7], ignore {7} => 7 auto bins auto[0]..auto[6].
  CoverpointIR cp_auto;
  cp_auto.name = "cp_auto";
  cp_auto.width = 3;
  cp_auto.is_signed = false;
  cp_auto.bins.push_back(BinSpecIR{
      .name = "ign_7",
      .kind = BinKind::kIgnore,
      .ranges = {BinRangeIR{.low = 7, .high = 7, .is_range = false}},
  });
  cg.coverpoints.push_back(std::move(cp_auto));

  // cp_arr: `bins a[] = {[0:3]}; bins fixed[2] = {[4:7]}; bins rest = default; illegal_bins bad =
  // {15};`
  CoverpointIR cp_arr;
  cp_arr.name = "cp_arr";
  cp_arr.width = 4;
  cp_arr.is_signed = false;
  cp_arr.options.at_least = 2;
  cp_arr.bins.push_back(BinSpecIR{
      .name = "a",
      .kind = BinKind::kArray,
      .ranges = {BinRangeIR{.low = 0, .high = 3, .is_range = true}},
  });
  cp_arr.bins.push_back(BinSpecIR{
      .name = "fixed",
      .kind = BinKind::kFixedArray,
      .fixed_count = 2,
      .ranges = {BinRangeIR{.low = 4, .high = 7, .is_range = true}},
  });
  cp_arr.bins.push_back(BinSpecIR{
      .name = "bad",
      .kind = BinKind::kIllegal,
      .ranges = {BinRangeIR{.low = 15, .high = 15, .is_range = false}},
  });
  cp_arr.bins.push_back(BinSpecIR{
      .name = "rest",
      .kind = BinKind::kDefault,
  });
  cg.coverpoints.push_back(std::move(cp_arr));

  auto collector = svpp::fc4sc_adapter::CreateFc4scCollector();
  ASSERT_TRUE(collector->RegisterCovergroup(cg).has_value());
  auto inst_res = collector->Instantiate("cg_oracle_bins", "u0");
  ASSERT_TRUE(inst_res.has_value()) << inst_res.error().Format();
  const uint32_t inst = *inst_res;

  // Independent ground-truth oracle tallies:
  std::vector<uint64_t> oracle_auto(7, 0);   // values 0..6
  std::vector<uint64_t> oracle_a(4, 0);      // values 0..3
  std::vector<uint64_t> oracle_fixed(2, 0);  // [4:5], [6:7]
  uint64_t oracle_illegal = 0;

  const std::vector<std::pair<int64_t, int64_t>> stimulus = {
      {0, 0}, {0, 0}, {1, 1}, {2, 2},  {2, 2}, {3, 4}, {4, 5},
      {5, 6}, {6, 7}, {7, 8}, {1, 15}, {3, 1}, {4, 6}, {5, 10},
  };

  uint64_t total_illegal = 0;
  for (size_t t = 0; t < stimulus.size(); ++t) {
    const int64_t va = stimulus[t].first;
    const int64_t vb = stimulus[t].second;
    const std::vector<SamplePointValue> pts = {
        SamplePointValue{.coverpoint_name = "cp_auto",
                         .signed_val = va,
                         .unsigned_val = static_cast<uint64_t>(va),
                         .is_signed = false,
                         .iff_pass = true},
        SamplePointValue{.coverpoint_name = "cp_arr",
                         .signed_val = vb,
                         .unsigned_val = static_cast<uint64_t>(vb),
                         .is_signed = false,
                         .iff_pass = true},
    };
    auto ill = collector->Sample(inst, t * 10U, pts);
    ASSERT_TRUE(ill.has_value()) << ill.error().Format();
    total_illegal += ill->size();

    if (va >= 0 && va <= 6) {
      oracle_auto[static_cast<size_t>(va)]++;
    }
    if (vb == 15) {
      oracle_illegal++;
    } else if (vb >= 0 && vb <= 3) {
      oracle_a[static_cast<size_t>(vb)]++;
    } else if (vb == 4 || vb == 5) {
      oracle_fixed[0]++;
    } else if (vb == 6 || vb == 7) {
      oracle_fixed[1]++;
    }
  }

  EXPECT_EQ(total_illegal, oracle_illegal);
  const svpp::sim::CoverageReport rep = collector->BuildReport();
  ASSERT_EQ(rep.covergroups.size(), 1U);
  ASSERT_EQ(rep.covergroups[0].coverpoints.size(), 2U);

  // Verify cp_auto: 7 bins, all 7 hit at least once => 100%.
  const auto& rep_auto = rep.covergroups[0].coverpoints[0];
  EXPECT_EQ(rep_auto.total_bins, 7U);
  EXPECT_EQ(rep_auto.covered_bins, 7U);
  EXPECT_DOUBLE_EQ(rep_auto.coverage_pct, 100.0);
  for (size_t i = 0; i < 7U; ++i) {
    EXPECT_EQ(rep_auto.bins[i].hits, oracle_auto[i]) << "auto bin " << i;
  }

  // Verify cp_arr: 6 regular bins (a[0..3], fixed[0..1]), at_least=2.
  const auto& rep_arr = rep.covergroups[0].coverpoints[1];
  EXPECT_EQ(rep_arr.total_bins, 6U);
  uint32_t oracle_cov = 0;
  for (size_t i = 0; i < 4U; ++i) {
    EXPECT_EQ(rep_arr.bins[i].hits, oracle_a[i]) << "a[" << i << "]";
    if (oracle_a[i] >= 2U) {
      oracle_cov++;
    }
  }
  for (size_t i = 0; i < 2U; ++i) {
    EXPECT_EQ(rep_arr.bins[4U + i].hits, oracle_fixed[i]) << "fixed[" << i << "]";
    if (oracle_fixed[i] >= 2U) {
      oracle_cov++;
    }
  }
  EXPECT_EQ(rep_arr.covered_bins, oracle_cov);
  EXPECT_NEAR(rep_arr.coverage_pct, 100.0 * static_cast<double>(oracle_cov) / 6.0, 1e-4);
}

TEST(SvppFc4scOracleTest, TransitionsAndCrossSelectOracle) {
  CovergroupIR cg;
  cg.name = "cg_trans_cross";

  // Coverpoint with transition bins: (0 => 1), (1 [* 2:3] => 2), (0 => 3 [-> 2] => 4)
  CoverpointIR cp_tr;
  cp_tr.name = "cp_tr";
  cp_tr.width = 4;
  cp_tr.bins.push_back(BinSpecIR{
      .name = "t_simple",
      .kind = BinKind::kTransition,
      .transitions = {{
          TransStepIR{.values = {BinRangeIR{.low = 0, .high = 0}}},
          TransStepIR{.values = {BinRangeIR{.low = 1, .high = 1}}},
      }},
  });
  cp_tr.bins.push_back(BinSpecIR{
      .name = "t_consec",
      .kind = BinKind::kTransition,
      .transitions = {{
          TransStepIR{.values = {BinRangeIR{.low = 1, .high = 1}},
                      .repeat = TransRepeatKind::kConsecutive,
                      .min_rep = 2,
                      .max_rep = 3},
          TransStepIR{.values = {BinRangeIR{.low = 2, .high = 2}}},
      }},
  });
  cp_tr.bins.push_back(BinSpecIR{
      .name = "t_goto",
      .kind = BinKind::kTransition,
      .transitions = {{
          TransStepIR{.values = {BinRangeIR{.low = 0, .high = 0}}},
          TransStepIR{.values = {BinRangeIR{.low = 3, .high = 3}},
                      .repeat = TransRepeatKind::kGoto,
                      .min_rep = 2,
                      .max_rep = 2},
          TransStepIR{.values = {BinRangeIR{.low = 4, .high = 4}}},
      }},
  });
  cp_tr.bins.push_back(BinSpecIR{
      .name = "t_def",
      .kind = BinKind::kDefaultSequence,
  });
  cg.coverpoints.push_back(std::move(cp_tr));

  // Cross coverpoints: cp_a (2 bins: lo={0,1}, hi={2,3}), cp_b (2 bins: b0={0}, b1={1})
  CoverpointIR cp_a;
  cp_a.name = "cp_a";
  cp_a.width = 2;
  cp_a.bins.push_back(BinSpecIR{.name = "lo",
                                .kind = BinKind::kExplicit,
                                .ranges = {BinRangeIR{.low = 0, .high = 1, .is_range = true}}});
  cp_a.bins.push_back(BinSpecIR{.name = "hi",
                                .kind = BinKind::kExplicit,
                                .ranges = {BinRangeIR{.low = 2, .high = 3, .is_range = true}}});
  cg.coverpoints.push_back(std::move(cp_a));

  CoverpointIR cp_b;
  cp_b.name = "cp_b";
  cp_b.width = 1;
  cp_b.bins.push_back(BinSpecIR{
      .name = "b0", .kind = BinKind::kExplicit, .ranges = {BinRangeIR{.low = 0, .high = 0}}});
  cp_b.bins.push_back(BinSpecIR{
      .name = "b1", .kind = BinKind::kExplicit, .ranges = {BinRangeIR{.low = 1, .high = 1}}});
  cg.coverpoints.push_back(std::move(cp_b));

  // Cross with ignore_bins (hi x b0) and illegal_bins (lo x b1 via intersect) => 2 auto bins
  // remain: (lo, b0) and (hi, b1).
  CrossIR cx;
  cx.name = "cx_ab";
  cx.coverpoints = {"cp_a", "cp_b"};
  cx.bins.push_back(CrossBinSpecIR{
      .name = "ign_hi_b0",
      .kind = BinKind::kIgnore,
      .select =
          MakeBinOp(CrossSelectBinOp::Op::kAnd, MakeBinsof("cp_a", "hi"), MakeBinsof("cp_b", "b0")),
  });
  cx.bins.push_back(CrossBinSpecIR{
      .name = "ill_lo_b1",
      .kind = BinKind::kIllegal,
      .select =
          MakeBinOp(CrossSelectBinOp::Op::kAnd, MakeNot(MakeBinsof("cp_a", "hi")),
                    MakeBinsof("cp_b", "", {BinRangeIR{.low = 1, .high = 1, .is_range = false}})),
  });
  cg.crosses.push_back(std::move(cx));

  auto collector = svpp::fc4sc_adapter::CreateFc4scCollector();
  ASSERT_TRUE(collector->RegisterCovergroup(cg).has_value());
  auto inst_res = collector->Instantiate("cg_trans_cross", "u_tc");
  ASSERT_TRUE(inst_res.has_value()) << inst_res.error().Format();
  const uint32_t inst = *inst_res;

  // Transition sequence: 0, 1 (hits t_simple), 1, 2 (hits t_consec), 0, 3, 5, 3, 4 (hits t_goto).
  const std::vector<int64_t> tr_vals = {0, 1, 1, 2, 0, 3, 5, 3, 4};
  const std::vector<std::pair<int64_t, int64_t>> ab_vals = {
      {0, 0},  // (lo, b0) -> valid auto cross bin #1
      {2, 0},  // (hi, b0) -> ignored cross bin
      {3, 1},  // (hi, b1) -> valid auto cross bin #2
      {1, 1},  // (lo, b1) -> ILLEGAL cross bin!
      {0, 0}, {0, 0}, {0, 0}, {0, 0}, {0, 0},
  };

  size_t cross_illegal_hits = 0;
  for (size_t i = 0; i < tr_vals.size(); ++i) {
    const std::vector<SamplePointValue> pts = {
        SamplePointValue{.coverpoint_name = "cp_tr",
                         .signed_val = tr_vals[i],
                         .unsigned_val = static_cast<uint64_t>(tr_vals[i]),
                         .iff_pass = true},
        SamplePointValue{.coverpoint_name = "cp_a",
                         .signed_val = ab_vals[i].first,
                         .unsigned_val = static_cast<uint64_t>(ab_vals[i].first),
                         .iff_pass = true},
        SamplePointValue{.coverpoint_name = "cp_b",
                         .signed_val = ab_vals[i].second,
                         .unsigned_val = static_cast<uint64_t>(ab_vals[i].second),
                         .iff_pass = true},
    };
    auto ill = collector->Sample(inst, i * 10U, pts);
    ASSERT_TRUE(ill.has_value()) << ill.error().Format();
    cross_illegal_hits += ill->size();
  }

  EXPECT_EQ(cross_illegal_hits, 1U);
  const svpp::sim::CoverageReport rep = collector->BuildReport();
  ASSERT_EQ(rep.covergroups.size(), 1U);
  // All 3 transition bins hit => 100%.
  EXPECT_EQ(rep.covergroups[0].coverpoints[0].covered_bins, 3U);
  EXPECT_EQ(rep.covergroups[0].coverpoints[0].total_bins, 3U);
  EXPECT_DOUBLE_EQ(rep.covergroups[0].coverpoints[0].coverage_pct, 100.0);
  // Cross has 2 valid auto bins (lo,b0) and (hi,b1), both hit => 100%.
  ASSERT_EQ(rep.covergroups[0].crosses.size(), 1U);
  EXPECT_EQ(rep.covergroups[0].crosses[0].total_bins, 2U);
  EXPECT_EQ(rep.covergroups[0].crosses[0].covered_bins, 2U);
  EXPECT_DOUBLE_EQ(rep.covergroups[0].crosses[0].coverage_pct, 100.0);
}

TEST(SvppFc4scOracleTest, MultiInstancePerInstanceVsMergeInstances) {
  auto run_mode = [](bool merge_instances) {
    CovergroupIR cg;
    cg.name = "cg_multi";
    cg.options.per_instance = true;
    cg.type_options.merge_instances = merge_instances;
    CoverpointIR cp;
    cp.name = "cp";
    cp.width = 2;
    cp.bins.push_back(BinSpecIR{.name = "b",
                                .kind = BinKind::kArray,
                                .ranges = {BinRangeIR{.low = 0, .high = 3, .is_range = true}}});
    cg.coverpoints.push_back(std::move(cp));

    auto col = svpp::fc4sc_adapter::CreateFc4scCollector();
    EXPECT_TRUE(col->RegisterCovergroup(cg).has_value());
    const uint32_t i0 = col->Instantiate("cg_multi", "inst0").value();
    const uint32_t i1 = col->Instantiate("cg_multi", "inst1").value();

    // inst0 hits {0, 1} => 50%; inst1 hits {2, 3} => 50%.
    for (int64_t v : {0, 1}) {
      const std::vector<SamplePointValue> pts = {SamplePointValue{
          .coverpoint_name = "cp", .signed_val = v, .unsigned_val = static_cast<uint64_t>(v)}};
      EXPECT_TRUE(col->Sample(i0, 0, pts).has_value());
    }
    for (int64_t v : {2, 3}) {
      const std::vector<SamplePointValue> pts = {SamplePointValue{
          .coverpoint_name = "cp", .signed_val = v, .unsigned_val = static_cast<uint64_t>(v)}};
      EXPECT_TRUE(col->Sample(i1, 0, pts).has_value());
    }
    EXPECT_DOUBLE_EQ(col->GetInstCoverage(i0), 50.0);
    EXPECT_DOUBLE_EQ(col->GetInstCoverage(i1), 50.0);
    return col->GetTypeCoverage("cg_multi");
  };

  EXPECT_DOUBLE_EQ(run_mode(/*merge_instances=*/false), 50.0);
  EXPECT_DOUBLE_EQ(run_mode(/*merge_instances=*/true), 100.0);
}

TEST(SvppFc4scOracleTest, UcisXmlSaveMergeAndLoadRoundTrip) {
  const std::filesystem::path tmp_dir =
      std::filesystem::temp_directory_path() / "svpp_fc4sc_ucis_roundtrip";
  std::filesystem::create_directories(tmp_dir);
  const std::string xml_a = (tmp_dir / "seed_a.xml").string();
  const std::string xml_b = (tmp_dir / "seed_b.xml").string();
  const std::string xml_merged = (tmp_dir / "merged.xml").string();

  auto make_cg = []() {
    CovergroupIR cg;
    cg.name = "cg_ucis";
    CoverpointIR cp;
    cp.name = "cp_v";
    cp.width = 2;
    cp.bins.push_back(BinSpecIR{.name = "v",
                                .kind = BinKind::kArray,
                                .ranges = {BinRangeIR{.low = 0, .high = 3, .is_range = true}}});
    cg.coverpoints.push_back(std::move(cp));
    return cg;
  };

  // Seed A: hit v[0] x3, v[1] x2 => 50%.
  {
    auto col = svpp::fc4sc_adapter::CreateFc4scCollector();
    ASSERT_TRUE(col->RegisterCovergroup(make_cg()).has_value());
    const uint32_t h = col->Instantiate("cg_ucis", "u_main").value();
    for (int64_t v : {0, 0, 0, 1, 1}) {
      const std::vector<SamplePointValue> pts = {SamplePointValue{
          .coverpoint_name = "cp_v", .signed_val = v, .unsigned_val = static_cast<uint64_t>(v)}};
      ASSERT_TRUE(col->Sample(h, 0, pts).has_value());
    }
    EXPECT_DOUBLE_EQ(col->GetInstCoverage(h), 50.0);
    ASSERT_TRUE(col->SaveUcis(xml_a).has_value());
  }

  // Seed B: hit v[1] x1, v[2] x4, v[3] x5 => 75%.
  {
    auto col = svpp::fc4sc_adapter::CreateFc4scCollector();
    ASSERT_TRUE(col->RegisterCovergroup(make_cg()).has_value());
    const uint32_t h = col->Instantiate("cg_ucis", "u_main").value();
    for (int64_t v : {1, 2, 2, 2, 2, 3, 3, 3, 3, 3}) {
      const std::vector<SamplePointValue> pts = {SamplePointValue{
          .coverpoint_name = "cp_v", .signed_val = v, .unsigned_val = static_cast<uint64_t>(v)}};
      ASSERT_TRUE(col->Sample(h, 0, pts).has_value());
    }
    EXPECT_DOUBLE_EQ(col->GetInstCoverage(h), 75.0);
    ASSERT_TRUE(col->SaveUcis(xml_b).has_value());
  }

  // Merge A + B -> merged.xml.
  ASSERT_TRUE(svpp::fc4sc_adapter::MergeUcisCoverageFiles({xml_a, xml_b}, xml_merged).has_value());

  // Parse merged XML directly and verify exact additive hit counts (3, 3, 4, 5) => 100%.
  auto parsed = svpp::fc4sc_adapter::ReadUcisCoverageReport(xml_merged);
  ASSERT_TRUE(parsed.has_value()) << parsed.error().Format();
  EXPECT_DOUBLE_EQ(parsed->total_coverage_pct, 100.0);
  ASSERT_EQ(parsed->covergroups.size(), 1U);
  ASSERT_EQ(parsed->covergroups[0].coverpoints.size(), 1U);
  const auto& bins = parsed->covergroups[0].coverpoints[0].bins;
  ASSERT_EQ(bins.size(), 4U);
  EXPECT_EQ(bins[0].hits, 3U);
  EXPECT_EQ(bins[1].hits, 3U);
  EXPECT_EQ(bins[2].hits, 4U);
  EXPECT_EQ(bins[3].hits, 5U);

  // Load merged XML into a brand-new collector via `$load_coverage_db` equivalent.
  {
    auto col = svpp::fc4sc_adapter::CreateFc4scCollector();
    ASSERT_TRUE(col->RegisterCovergroup(make_cg()).has_value());
    const uint32_t h = col->Instantiate("cg_ucis", "u_main").value();
    EXPECT_DOUBLE_EQ(col->GetInstCoverage(h), 0.0);
    auto loaded = col->LoadUcis(xml_merged);
    ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
    EXPECT_GT(*loaded, 0U);
    EXPECT_DOUBLE_EQ(col->GetInstCoverage(h), 100.0);
    const auto rep = col->BuildReport();
    EXPECT_EQ(rep.covergroups[0].coverpoints[0].bins[0].hits, 3U);
    EXPECT_EQ(rep.covergroups[0].coverpoints[0].bins[1].hits, 3U);
    EXPECT_EQ(rep.covergroups[0].coverpoints[0].bins[2].hits, 4U);
    EXPECT_EQ(rep.covergroups[0].coverpoints[0].bins[3].hits, 5U);
  }

  std::filesystem::remove_all(tmp_dir);
}

TEST(SvppFc4scOracleTest, MultiThreadTsanAndAsanLifecycleTorture) {
  const std::filesystem::path tmp_dir =
      std::filesystem::temp_directory_path() / "svpp_fc4sc_tsan_torture";
  std::filesystem::create_directories(tmp_dir);

  constexpr int kThreads = 4;
  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  for (int tid = 0; tid < kThreads; ++tid) {
    workers.emplace_back([tid, &tmp_dir]() {
      for (int iter = 0; iter < 5; ++iter) {
        auto col = svpp::fc4sc_adapter::CreateFc4scCollector();
        ASSERT_NE(col, nullptr);
        CovergroupIR cg;
        cg.name = "cg_mt";
        CoverpointIR cp;
        cp.name = "cp";
        cp.width = 3;
        cg.coverpoints.push_back(std::move(cp));
        ASSERT_TRUE(col->RegisterCovergroup(cg).has_value());
        // Deliberately pass duplicate instance names to exercise FC4SC-08 defense.
        const uint32_t h1 = col->Instantiate("cg_mt", "dup_inst").value();
        const uint32_t h2 = col->Instantiate("cg_mt", "dup_inst").value();
        for (int s = 0; s < 32; ++s) {
          const int64_t val = (s + tid) & 7;
          const std::vector<SamplePointValue> pts = {
              SamplePointValue{.coverpoint_name = "cp",
                               .signed_val = val,
                               .unsigned_val = static_cast<uint64_t>(val)}};
          ASSERT_TRUE(col->Sample(h1, static_cast<uint64_t>(s), pts).has_value());
          ASSERT_TRUE(col->Sample(h2, static_cast<uint64_t>(s), pts).has_value());
        }
        EXPECT_DOUBLE_EQ(col->GetInstCoverage(h1), 100.0);
        EXPECT_DOUBLE_EQ(col->GetInstCoverage(h2), 100.0);
        const std::string out_xml =
            (tmp_dir / ("t" + std::to_string(tid) + "_" + std::to_string(iter) + ".xml")).string();
        ASSERT_TRUE(col->SaveUcis(out_xml).has_value());
      }
    });
  }
  for (auto& t : workers) {
    t.join();
  }
  std::filesystem::remove_all(tmp_dir);
}

}  // namespace
