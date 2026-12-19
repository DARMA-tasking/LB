/*
//@HEADER
// *****************************************************************************
//
//                    cluster_transfer_base.h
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

#if !defined INCLUDED_VT_LB_ALGO_TEMPEREDLB_CLUSTER_TRANSFER_BASE_H
#define INCLUDED_VT_LB_ALGO_TEMPEREDLB_CLUSTER_TRANSFER_BASE_H

#include <vt-lb/algo/temperedlb/clustering.h>
#include <vt-lb/algo/temperedlb/configuration.h>
#include <vt-lb/algo/temperedlb/task_cluster_summary_info.h>
#include <vt-lb/algo/temperedlb/transfer_util.h>
#include <vt-lb/algo/temperedlb/work_model.h>
#include <vt-lb/model/PhaseData.h>

#include <unordered_map>
#include <vector>

namespace vt_lb::algo::temperedlb {

/// A cluster exchange between this rank and one destination, and its effect
struct SwapCandidate {
  int dst_rank = -1;
  int give_cluster_gid = -1;
  int recv_cluster_gid = -1;
  double this_work_before = 0.0;
  double this_work_after = 0.0;
  WorkBreakdown this_work_breakdown_after = {};
  double dst_work_before = 0.0;
  double dst_work_after = 0.0;
  WorkBreakdown dst_work_breakdown_after = {};
  /// How much the pair's maximum work drops
  double improvement = 0.0;
  /// How much the pair's total work drops, the tie-break among plateau moves
  double total_improvement = 0.0;

  bool isImproving() const {
    return improvement > 0.0 or (improvement == 0.0 and total_improvement > 0.0);
  }
};

/// The tasks of one cluster in flight, with their edges and shared blocks
struct ClusterPayload {
  std::vector<model::Task> tasks;
  std::vector<model::Edge> edges;
  std::vector<model::SharedBlock> shared_blocks;

  template <typename SerializerT>
  void serialize(SerializerT& s) {
    s | tasks;
    s | edges;
    s | shared_blocks;
  }
};

/**
 * @struct ClusterTransferBase
 *
 * @brief Local state and bookkeeping shared by the cluster transfer schemes
 *
 * Owns this rank's view of every rank's clusters and the phase data edits a
 * cluster move makes. The schemes differ only in how they agree on a move, so
 * they keep the communicator and message protocol for themselves.
 */
struct ClusterTransferBase {
  ClusterTransferBase(
    int rank,
    model::PhaseData& pd,
    Configuration const& config,
    Clusterer* clusterer,
    int global_max_clusters,
    std::unordered_map<int, RankClusterInfo> const& cluster_info
  );

  /// A rank's cluster info as currently known here
  RankClusterInfo const& rankInfo(int rank) const;

  /// This rank's incrementally-maintained cluster info
  RankClusterInfo const& thisRankInfo() const;

  /// Drop a cluster leaving this rank from the bookkeeping
  void outgoingCluster(int cluster_gid, TaskClusterSummaryInfo const& summary);

  /// Add a cluster arriving on this rank to the bookkeeping
  void incomingCluster(int cluster_gid, TaskClusterSummaryInfo const& summary);

protected:
  double rankWork(RankClusterInfo const& info) const;
  double rankWork(
    RankClusterInfo const& info, WorkBreakdown const& breakdown
  ) const;

  /**
   * @brief Cost a swap from both sides; a -1 gid means nothing moves that way
   *
   * Infeasible swaps come back with an improvement of negative infinity.
   */
  SwapCandidate evaluateSwap(
    RankUpdateContext const& this_ctx,
    int dst_rank,
    RankClusterInfo const& dst_info,
    RankUpdateContext const& dst_ctx,
    double this_work_before,
    double dst_work_before,
    int give_gid,
    int recv_gid
  ) const;

  /// Remove a cluster's tasks from the phase data, retargeting their edges
  ClusterPayload extractCluster(
    int dst_rank, int cluster_gid, TaskClusterSummaryInfo const& summary
  );

  /// Add an accepted cluster's tasks to the phase data and bookkeeping
  void insertCluster(
    int cluster_gid,
    TaskClusterSummaryInfo const& summary,
    ClusterPayload const& payload
  );

  /// Take back a cluster the destination rejected
  void restoreCluster(
    int cluster_gid,
    TaskClusterSummaryInfo const& summary,
    std::vector<model::Task> const& tasks
  );

  /**
   * @brief Update our views of both ranks after a swap went through
   *
   * The given cluster's summary is passed in because sending the cluster
   * already dropped it from this rank's summaries.
   */
  void recordAcceptedSwap(
    SwapCandidate const& swap, TaskClusterSummaryInfo const& give_summary
  );

  int const rank_;
  model::PhaseData& pd_;
  Clusterer* clusterer_ = nullptr;
  std::unordered_map<int, RankClusterInfo> cluster_info_;
  Configuration const& config_;
};

} /* end namespace vt_lb::algo::temperedlb */

#endif /*INCLUDED_VT_LB_ALGO_TEMPEREDLB_CLUSTER_TRANSFER_BASE_H*/
