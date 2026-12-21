#include "search.h"
#include "traffic.h"

#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

namespace valhalla::georgia {
using namespace detail;

struct Router::Impl {
  explicit Impl(std::shared_ptr<const Graph> g) : graph(std::move(g)) {
  }
  std::shared_ptr<const Graph> graph;
  std::shared_ptr<const Traffic> traffic;
  Tree tree;
  Stats stats{};
};

Router::Router(std::string_view survey, const Settings& settings) : Router(load(survey, settings)) {
}

Router::Router(std::shared_ptr<const Graph> graph) : impl_(std::make_unique<Impl>(std::move(graph))) {
}
Router::Router(Router&&) noexcept = default;
Router& Router::operator=(Router&&) noexcept = default;
Router::~Router() = default;

Router Router::fork() const {
  Router worker(impl_->graph);
  worker.impl_->traffic = impl_->traffic;
  worker.impl_->tree.accelerator = IndexedSearch(impl_->tree.accelerator.index());
  return worker;
}

void Router::set_traffic(std::string_view snapshot, const Interrupt& interrupt) {
  Budget budget{Clock::now() + std::chrono::seconds(30), interrupt};
  impl_->traffic = read_traffic(*impl_->graph, snapshot, impl_->traffic.get(), budget);
  impl_->tree.discard_live_search();
}

void Router::prepare(std::string_view request, Permissions permissions, const Interrupt& interrupt) {
  Budget budget{Clock::now(), interrupt};
  const auto& g = *impl_->graph;
  auto q = parse(g, request, permissions, budget);
  if (impl_->tree.accelerator.matches(q.policy))
    return;
  budget.deadline = Clock::now() + std::chrono::seconds(60);
  impl_->tree.accelerator = IndexedSearch(Hierarchy::build(g, q.policy, budget));
}

std::string
Router::route(std::string_view request, Permissions permissions, const Interrupt& interrupt) {
  Budget budget{Clock::now(), interrupt};
  impl_->stats = {};
  struct RecordPeak {
    const SearchMemory& memory;
    Stats& stats;
    ~RecordPeak() {
      stats.peak_scratch_bytes = memory.peak();
    }
  } record{budget.memory, impl_->stats};
  const auto& g = *impl_->graph;
  auto q = parse(g, request, permissions, budget, impl_->traffic);
  auto plan = impl_->tree.solve(g, q, budget, impl_->stats);
  budget.check();
  return serialize(g, q, plan, budget);
}

const Stats& Router::stats() const {
  return impl_->stats;
}

const std::string& Router::generation() const {
  return impl_->graph->generation;
}

std::string Router::tile_manifest() const {
  rapidjson::StringBuffer buf;
  rapidjson::Writer<rapidjson::StringBuffer> out(buf);
  out.StartArray();
  for (const auto& [base, values] : impl_->graph->tiles) {
    out.StartArray();
    out.Uint(base);
    for (auto value : values)
      out.Uint64(value);
    out.EndArray();
  }
  out.EndArray();
  return {buf.GetString(), buf.GetSize()};
}

} // namespace valhalla::georgia
