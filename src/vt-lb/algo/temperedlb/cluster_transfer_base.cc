/*
//@HEADER
// *****************************************************************************
//
//                    cluster_transfer_base.cc
//                 DARMA/vt-lb => Virtual Transport/Load Balancers
//
// Copyright 2019-2024 National Technology & Engineering Solutions of Sandia, LLC
// (NTESS). Under the terms of Contract DE-NA0003525 with NTESS, the U.S.
// Government retains certain rights in this software.
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are met:
//
// * Redistributions of source code must retain the above copyright notice,
//   this list of conditions and the following disclaimer.
//
// * Redistributions in binary form must reproduce the above copyright notice,
//   this list of conditions and the following disclaimer in the documentation
//   and/or other materials provided with the distribution.
//
// * Neither the name of the copyright holder nor the names of its
//   contributors may be used to endorse or promote products derived from this
//   software without specific prior written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
// AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
// IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
// ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE
// LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
// CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
// SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
// INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
// CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
// ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
// POSSIBILITY OF SUCH DAMAGE.
//
// Questions? Contact darma@sandia.gov
//
// *****************************************************************************
//@HEADER
*/

#include <vt-lb/algo/temperedlb/cluster_transfer_base.h>
#include <vt-lb/algo/temperedlb/cluster_summarizer.h>
#include <vt-lb/util/assert.h>

#include <algorithm>
#include <limits>
#include <set>

namespace vt_lb::algo::temperedlb {

ClusterTransferBase::ClusterTransferBase(
  int rank,
  model::PhaseData& pd,
  Configuration const& config,
  Clusterer* clusterer,
  int global_max_clusters,
  std::unordered_map<int, RankClusterInfo> const& cluster_info
) : rank_(rank),
    pd_(pd),
    clusterer_(clusterer),
    cluster_info_(cluster_info),
    config_(config)
{
  // Global IDs travel with a cluster, so migrations never need to remap them
  if (clusterer_) {
    clusterer_->remapClusterIDs(
      ClusterSummarizerUtil::buildLocalToGlobalClusterIDMap(
        rank_, global_max_clusters, clusterer_->clusters()
      )
    );
  }
}

RankClusterInfo const& ClusterTransferBase::rankInfo(int rank) const {
  return cluster_info_.at(rank);
}

RankClusterInfo const& ClusterTransferBase::thisRankInfo() const {
  return rankInfo(rank_);
}

void ClusterTransferBase::outgoingCluster(
  int cluster_gid, TaskClusterSummaryInfo const& summary
) {
  auto& info = cluster_info_[rank_];
  auto iter = info.cluster_summaries.find(cluster_gid);
  vt_lb_assert(
    iter != info.cluster_summaries.end(),
    "outgoingCluster: cluster_gid not found in local summaries"
  );
  // Must be computed against the pre-swap summaries: the calculator reclassifies
  // edges and shared blocks by comparing local membership before and after
  auto const new_breakdown =
    WorkModelCalculator::computeWorkUpdateSummary(config_, info, {}, summary);
  info.cluster_summaries.erase(iter);
  info.rank_breakdown = new_breakdown;
}

void ClusterTransferBase::incomingCluster(
  int cluster_gid, TaskClusterSummaryInfo const& summary
) {
  vt_lb_assert(
    cluster_gid != -1, "incomingCluster: cluster_gid must be a real cluster"
  );
  auto& info = cluster_info_[rank_];
  // Must be computed against the pre-swap summaries; see outgoingCluster
  auto const new_breakdown =
    WorkModelCalculator::computeWorkUpdateSummary(config_, info, summary, {});
  info.cluster_summaries[cluster_gid] = summary;
  info.rank_breakdown = new_breakdown;
}

double ClusterTransferBase::rankWork(RankClusterInfo const& info) const {
  return rankWork(info, info.rank_breakdown);
}

double ClusterTransferBase::rankWork(
  RankClusterInfo const& info, WorkBreakdown const& breakdown
) const {
  // Only the compute coefficient varies by rank.
  auto model = config_.work_model_;
  model.rank_alpha = info.rank_alpha;
  return WorkModelCalculator::computeWork(model, breakdown);
}

SwapCandidate ClusterTransferBase::evaluateSwap(
  RankUpdateContext const& this_ctx,
  int dst_rank,
  RankClusterInfo const& dst_info,
  RankUpdateContext const& dst_ctx,
  double this_work_before,
  double dst_work_before,
  int give_gid,
  int recv_gid
) const {
  SwapCandidate c{};
  c.dst_rank = dst_rank;
  c.give_cluster_gid = give_gid;
  c.recv_cluster_gid = recv_gid;
  c.this_work_before = this_work_before;
  c.dst_work_before = dst_work_before;

  auto const& this_info = thisRankInfo();

  TaskClusterSummaryInfo to_add_this{};
  TaskClusterSummaryInfo to_remove_this{};
  TaskClusterSummaryInfo to_add_dst{};
  TaskClusterSummaryInfo to_remove_dst{};

  if (give_gid != -1) {
    to_remove_this = to_add_dst = this_info.cluster_summaries.at(give_gid);
  }
  if (recv_gid != -1) {
    to_add_this = to_remove_dst = dst_info.cluster_summaries.at(recv_gid);
  }

  if (
    config_.hasMemoryInfo() and (
      not WorkModelCalculator::checkMemoryFitUpdate(
        config_, this_ctx, this_info, to_add_this, to_remove_this
      ) or
      not WorkModelCalculator::checkMemoryFitUpdate(
        config_, dst_ctx, dst_info, to_add_dst, to_remove_dst
      )
    )
  ) {
    c.improvement = -std::numeric_limits<double>::infinity();
    return c;
  }

  c.this_work_breakdown_after = WorkModelCalculator::computeWorkUpdateSummary(
    config_, this_ctx, this_info, to_add_this, to_remove_this
  );
  c.this_work_after = rankWork(this_info, c.this_work_breakdown_after);

  c.dst_work_breakdown_after = WorkModelCalculator::computeWorkUpdateSummary(
    config_, dst_ctx, dst_info, to_add_dst, to_remove_dst
  );
  c.dst_work_after = rankWork(dst_info, c.dst_work_breakdown_after);

  c.improvement =
    std::max(this_work_before, dst_work_before) -
    std::max(c.this_work_after, c.dst_work_after);
  c.total_improvement =
    (this_work_before + dst_work_before) - (c.this_work_after + c.dst_work_after);
  return c;
}

ClusterPayload ClusterTransferBase::extractCluster(
  int dst_rank, int cluster_gid, TaskClusterSummaryInfo const& summary
) {
  vt_lb_assert(
    clusterer_ != nullptr, "Clusterer must be initialized to migrate clusters"
  );

  ClusterPayload payload;
  std::set<model::SharedBlockType> shared_block_ids;

  for (auto const& [task_id, task_cluster_id] : clusterer_->taskToCluster()) {
    if (task_cluster_id != cluster_gid) {
      continue;
    }
    auto const* task = pd_.getTask(task_id);
    vt_lb_assert(task != nullptr, "Task must exist locally to migrate");
    payload.tasks.push_back(*task);

    for (auto& edge : pd_.getCommunicationsRef()) {
      bool const from = edge.getFrom() == task->getId();
      bool const to = edge.getTo() == task->getId();
      if (from) {
        edge.setFromRank(dst_rank);
      }
      if (to) {
        edge.setToRank(dst_rank);
      }
      if (from or to) {
        payload.edges.push_back(edge);
      }
    }

    for (auto const& sb_id : task->getSharedBlocks()) {
      if (shared_block_ids.insert(sb_id).second) {
        payload.shared_blocks.push_back(*pd_.getSharedBlock(sb_id));
      }
    }

    // Gone unless the destination rejects it and sends it back
    pd_.eraseTask(task_id);
  }

  outgoingCluster(cluster_gid, summary);
  return payload;
}

void ClusterTransferBase::insertCluster(
  int cluster_gid,
  TaskClusterSummaryInfo const& summary,
  ClusterPayload const& payload
) {
  std::vector<model::TaskType> task_ids;
  for (auto const& task : payload.tasks) {
    pd_.addTask(task);
    task_ids.push_back(task.getId());
  }

  for (auto edge : payload.edges) {
    if (pd_.getTask(edge.getFrom()) != nullptr) {
      edge.setFromRank(rank_);
    }
    if (pd_.getTask(edge.getTo()) != nullptr) {
      edge.setToRank(rank_);
    }
    pd_.addCommunication(edge);
  }

  for (auto const& sb : payload.shared_blocks) {
    if (not pd_.hasSharedBlock(sb.getId())) {
      pd_.addSharedBlock(sb);
    }
  }

  if (cluster_gid != -1) {
    // Lets a later move find this cluster's tasks
    clusterer_->addCluster(task_ids, cluster_gid);
    incomingCluster(cluster_gid, summary);
  }
}

void ClusterTransferBase::restoreCluster(
  int cluster_gid,
  TaskClusterSummaryInfo const& summary,
  std::vector<model::Task> const& tasks
) {
  for (auto const& task : tasks) {
    pd_.addTask(task);
    for (auto& edge : pd_.getCommunicationsRef()) {
      if (edge.getFrom() == task.getId()) {
        edge.setFromRank(rank_);
      }
      if (edge.getTo() == task.getId()) {
        edge.setToRank(rank_);
      }
    }
  }

  // A receive-only swap sends nothing, so there is nothing to restore
  if (cluster_gid != -1) {
    incomingCluster(cluster_gid, summary);
  }
}

void ClusterTransferBase::recordAcceptedSwap(
  SwapCandidate const& swap, TaskClusterSummaryInfo const& give_summary
) {
  auto& ci_r = cluster_info_[rank_];
  auto& ci_d = cluster_info_[swap.dst_rank];

  ci_r.rank_breakdown = swap.this_work_breakdown_after;
  ci_d.rank_breakdown = swap.dst_work_breakdown_after;

  if (swap.give_cluster_gid != -1) {
    ci_d.cluster_summaries[swap.give_cluster_gid] = give_summary;
    ci_r.cluster_summaries.erase(swap.give_cluster_gid);
  }

  if (swap.recv_cluster_gid != -1) {
    if (
      auto it = ci_d.cluster_summaries.find(swap.recv_cluster_gid);
      it != ci_d.cluster_summaries.end()
    ) {
      ci_r.cluster_summaries[swap.recv_cluster_gid] = it->second;
      ci_d.cluster_summaries.erase(it);
    }
  }
}

} /* end namespace vt_lb::algo::temperedlb */
