/*
//@HEADER
// *****************************************************************************
//
//                         relaxed_cluster_transfer.h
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

#if !defined INCLUDED_VT_LB_ALGO_TEMPEREDLB_RELAXED_CLUSTER_TRANSFER_H
#define INCLUDED_VT_LB_ALGO_TEMPEREDLB_RELAXED_CLUSTER_TRANSFER_H

#include <vt-lb/algo/temperedlb/cluster_transfer_base.h>
#include <vt-lb/algo/temperedlb/transfer.h>
#include <vt-lb/algo/temperedlb/statistics.h>
#include <comm/comm/comm_traits.h>
#include <vt-lb/util/assert.h>
#include <comm/util/logging.h>

#include <algorithm>
#include <unordered_map>
#include <vector>

#define PRINT_TOP_N_CANDIDATES 0

namespace vt_lb::algo::temperedlb {

template <COMM_COMMUNICATOR CommT>
struct RelaxedClusterTransfer : ClusterTransferBase {
#if !COMM_HAS_CONCEPTS
  static_assert(comm::Communicator<CommT>, "CommT must satisfy the communicator interface");
#endif

  using ThisType = RelaxedClusterTransfer<CommT>;
  using HandleType = typename CommT::template HandleType<ThisType>;
  using Candidate = SwapCandidate;

  RelaxedClusterTransfer(
    CommT& comm,
    model::PhaseData& pd,
    Configuration const& config,
    Clusterer* clusterer,
    int global_max_clusters,
    std::unordered_map<int, RankClusterInfo> const& cluster_info,
    Statistics stats
  ) : ClusterTransferBase(
        comm.getRank(), pd, config, clusterer, global_max_clusters, cluster_info
      ),
      comm_(comm.clone()),
      handle_(comm_.template registerInstanceCollective<ThisType>(this)),
      stats_(stats)
  { }

  Candidate findBestSwapCandidate() {
    auto const& this_rank_info = thisRankInfo();
    auto const& local_cluster_summaries = this_rank_info.cluster_summaries;
    auto const this_ctx = WorkModelCalculator::makeRankUpdateContext(this_rank_info);
    auto const this_work = rankWork(this_rank_info);

    std::vector<int> dest_ranks;
    std::unordered_map<int, RankUpdateContext> dst_ctx;
    dest_ranks.reserve(cluster_info_.size());
    for (auto const& [rank, info] : cluster_info_) {
      if (rank != rank_) {
        dest_ranks.push_back(rank);
        dst_ctx.emplace(rank, WorkModelCalculator::makeRankUpdateContext(info));
      }
    }

    std::vector<Candidate> candidates;

    auto eval_swap = [&](int dst_rank, int give_gid, int recv_gid) {
      auto const& dst_info = cluster_info_.at(dst_rank);
      return evaluateSwap(
        this_ctx, dst_rank, dst_info, dst_ctx.at(dst_rank), this_work,
        rankWork(dst_info), give_gid, recv_gid
      );
    };

    // Null swap candidates
    for (auto const& [give_gid, _] : local_cluster_summaries) {
      for (int dst : dest_ranks) {
        candidates.emplace_back(eval_swap(dst, give_gid, -1));
      }
    }

    // Receive-only candidates
    for (int dst : dest_ranks) {
      auto const& dst_summaries = cluster_info_.at(dst).cluster_summaries;
      for (auto const& [recv_gid, _] : dst_summaries) {
        candidates.emplace_back(eval_swap(dst, -1, recv_gid));
      }
    }

    if (candidates.empty()) {
      COMM_LOG(::comm::util::loadBalancerComponent(), normal, "RelaxedClusterTransfer: no swap candidates\n");
      return Candidate{};
    }

    // Sort by descending improvement; tie-breakers by this rank’s post-work then destination’s
    std::sort(
      candidates.begin(), candidates.end(),
      [](Candidate const& a, Candidate const& b) {
        if (a.improvement != b.improvement) return a.improvement > b.improvement;
        if (a.this_work_after != b.this_work_after) return a.this_work_after < b.this_work_after;
        return a.dst_work_after < b.dst_work_after;
      }
    );

#if PRINT_TOP_N_CANDIDATES
    // Print top N candidates
    int n_print = std::min(5, static_cast<int>(candidates.size()));
    for (int i = 0; i < n_print; ++i) {
      const auto& c = candidates[i];
      COMM_LOG(
        ::comm::util::loadBalancerComponent(), normal,
        "RelaxedClusterTransfer: candidate[{}] dst_rank={} give_gid={} recv_gid={} "
        "this_work_after={:.2f} dst_work_after={:.2f} improvement={:.2f}\n",
        i, c.dst_rank, c.give_cluster_gid, c.recv_cluster_gid,
        c.this_work_after, c.dst_work_after, c.improvement
      );
    }
#endif

    auto const& best = candidates.front();
    COMM_LOG(
      ::comm::util::loadBalancerComponent(), normal,
      "RelaxedClusterTransfer: best candidate dst_rank={} give_gid={} recv_gid={} "
      "this_work_before={:.2f} this_work_after={:.2f} dst_work_before={:.2f} dst_work_after={:.2f} improvement={:.2f}\n",
      best.dst_rank, best.give_cluster_gid, best.recv_cluster_gid,
      best.this_work_before, best.this_work_after, best.dst_work_before, best.dst_work_after, best.improvement
    );

    return best;
  }

  void run() {
    if (rankWork(thisRankInfo()) <= stats_.avg) {
      // do nothing
    } else {
      bool found_good_swap = true;

      while (found_good_swap && transaction_status_ != TransactionStatus::Rejected) {
        auto best = findBestSwapCandidate();
        TaskClusterSummaryInfo give_cluster_summary{};
        if (best.improvement > 0.0) {
          COMM_LOG(
            ::comm::util::loadBalancerComponent(), normal,
            "RelaxedClusterTransfer: executing swap dst_rank={} give_gid={} recv_gid={} "
            "this_work_after={:.2f} dst_work_after={:.2f} improvement={:.2f}\n",
            best.dst_rank, best.give_cluster_gid, best.recv_cluster_gid,
            best.this_work_after, best.dst_work_after, best.improvement
          );
          if (best.give_cluster_gid != -1) {
            give_cluster_summary = thisRankInfo().cluster_summaries.at(best.give_cluster_gid);
          }
          this->migrateCluster(
            best.dst_rank, best.give_cluster_gid, give_cluster_summary, best.recv_cluster_gid,
            false, best.dst_work_before
          );
        } else {
          found_good_swap = false;
          continue;
        }

        transaction_status_ = TransactionStatus::Pending;
        while (transaction_status_ == TransactionStatus::Pending && this->comm_.poll()) {
          // do nothing
        }

        if (transaction_status_ == TransactionStatus::Accepted) {
          COMM_LOG(
            ::comm::util::loadBalancerComponent(), normal,
            "RelaxedClusterTransfer: swap accepted dst_rank={} give_gid={} recv_gid={}\n",
            best.dst_rank, best.give_cluster_gid, best.recv_cluster_gid
          );

          recordAcceptedSwap(best, give_cluster_summary);

          COMM_LOG(
            ::comm::util::loadBalancerComponent(), normal,
            "RelaxedClusterTransfer: post-swap this_rank={} new_work={:.2f}\n",
            rank_, rankWork(thisRankInfo())
          );
        }
      }
    }

    // Just wait for termination and process requests
    while (this->comm_.poll()) {
      // do nothing
    }
  }

  void migrateCluster(
    int const rank,
    int cluster_gid,
    TaskClusterSummaryInfo cluster_gid_summary,
    int request_cluster_gid,
    bool sending_requested_cluster = false,
    double dst_work_before = 0.0
  ) {
    ClusterPayload payload;
    if (cluster_gid != -1) {
      payload = extractCluster(rank, cluster_gid, cluster_gid_summary);
    }

    COMM_LOG(
      ::comm::util::loadBalancerComponent(), normal,
      "RelaxedClusterTransfer::migrateCluster: migrating cluster_gid={} with {} tasks {} edges to rank {}\n",
      cluster_gid, payload.tasks.size(), payload.edges.size(), rank
    );

    handle_[rank].template send<&ThisType::migrationClusterHandler>(
      rank_, cluster_gid, cluster_gid_summary, payload, request_cluster_gid,
      sending_requested_cluster, dst_work_before
    );
  }

  void migrationClusterHandler(
    int from_rank,
    int cluster_gid,
    TaskClusterSummaryInfo cluster_gid_summary,
    ClusterPayload const& payload,
    int request_cluster_gid,
    bool sending_requested_cluster,
    double dst_work_before
  ) {
    // A cluster sent back to complete a swap is always accepted
    bool accept =
      sending_requested_cluster ||
      acceptIncomingClusterSwap(from_rank, cluster_gid, cluster_gid_summary, request_cluster_gid, dst_work_before);

    if (not accept) {
      COMM_LOG(
        ::comm::util::loadBalancerComponent(), normal,
        "RelaxedClusterTransfer::migrationClusterHandler: rejecting incoming cluster_gid={} from rank {}\n",
        cluster_gid, from_rank
      );
      handle_[from_rank].template send<&ThisType::sendBackClusterHandler>(
        cluster_gid, cluster_gid_summary, payload.tasks
      );
      return;
    }

    insertCluster(cluster_gid, cluster_gid_summary, payload);

    if (request_cluster_gid != -1) {
      auto const& summaries = thisRankInfo().cluster_summaries;
      auto iter = summaries.find(request_cluster_gid);
      vt_lb_assert(
        iter != summaries.end(),
        "request_cluster_gid not found in local summaries"
      );
      // Send back the requested cluster
      migrateCluster(from_rank, request_cluster_gid, iter->second, -1, true);
    } else if (sending_requested_cluster) {
      transactionComplete(TransactionStatus::Accepted);
    } else {
      // A one-sided give, so tell the sender it is done
      handle_[from_rank].template send<&ThisType::clusterAccepted>(cluster_gid);
    }
  }

  void clusterAccepted([[maybe_unused]] int cluster_gid) {
    transactionComplete(TransactionStatus::Accepted);
  }

  void sendBackClusterHandler(
    int cluster_gid,
    TaskClusterSummaryInfo cluster_gid_summary,
    std::vector<model::Task> const& tasks
  ) {
    restoreCluster(cluster_gid, cluster_gid_summary, tasks);
    transactionComplete(TransactionStatus::Rejected);
  }

  void transactionComplete(TransactionStatus status) {
    transaction_status_ = status;
  }

  bool acceptIncomingClusterSwap(
    [[maybe_unused]] int from_rank,
    [[maybe_unused]] int give_cluster_gid,
    [[maybe_unused]] TaskClusterSummaryInfo const& give_cluster_gid_summary,
    int recv_cluster_gid,
    double dst_work_before
  ) {
    auto const& cluster_summaries = thisRankInfo().cluster_summaries;
    bool contains_cluster =
      cluster_summaries.find(recv_cluster_gid) != cluster_summaries.end();
    bool has_cluster_or_null =
      recv_cluster_gid == -1 ||
      contains_cluster;

    auto current_work = rankWork(thisRankInfo());

    COMM_LOG(
      ::comm::util::loadBalancerComponent(), normal,
      "RelaxedClusterTransfer::acceptIncomingClusterSwap cluster_gid={}, has_cluster_or_null={}, current_work={}, max_work={}, dst_work_before={}\n",
      recv_cluster_gid, has_cluster_or_null, current_work, stats_.max, dst_work_before
    );

    // For relaxed approach, we accept if we still have the recv_cluster_gid
    if (has_cluster_or_null && current_work <= dst_work_before) {
      return true;
    }
    return false;
  }

private:
  CommT comm_;
  HandleType handle_;
  Statistics stats_;
  TransactionStatus transaction_status_ = TransactionStatus::Pending;
};

} /* end namespace vt_lb::algo::temperedlb */

#endif /*INCLUDED_VT_LB_ALGO_TEMPEREDLB_RELAXED_CLUSTER_TRANSFER_H*/
