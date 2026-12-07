/*
//@HEADER
// *****************************************************************************
//
//                          strict_cluster_transfer.h
//                 DARMA/vt-lb => Virtual Transport/Load Balancers
//
// Copyright 2019-2024 National Technology & Engineering Solutions of Sandia,
// LLC (NTESS). Under the terms of Contract DE-NA0003525 with NTESS, the U.S.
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

#if !defined INCLUDED_VT_LB_ALGO_TEMPEREDLB_STRICT_CLUSTER_TRANSFER_H
#define INCLUDED_VT_LB_ALGO_TEMPEREDLB_STRICT_CLUSTER_TRANSFER_H

#include <vt-lb/algo/temperedlb/transfer.h>
#include <vt-lb/model/PhaseData.h>
#include <vt-lb/algo/temperedlb/statistics.h>
#include <comm/comm/comm_traits.h>
#include <vt-lb/algo/temperedlb/work_model.h>
#include <vt-lb/algo/temperedlb/configuration.h>
#include <vt-lb/algo/temperedlb/cluster_summarizer.h>
#include <vt-lb/util/assert.h>
#include <comm/util/logging.h>

#include <cstdint>
#include <optional>
#include <set>
#include <unordered_map>
#include <limits>

namespace vt_lb::algo::temperedlb {

template <COMM_COMMUNICATOR CommT>
struct StrictClusterTransfer {
#if !COMM_HAS_CONCEPTS
  static_assert(comm::Communicator<CommT>, "CommT must satisfy the communicator interface");
#endif

  using ThisType = StrictClusterTransfer<CommT>;
  using HandleType = typename CommT::template HandleType<ThisType>;

  StrictClusterTransfer(
    CommT& comm,
    model::PhaseData& pd,
    Configuration const& config,
    Clusterer* clusterer,
    int global_max_clusters,
    std::unordered_map<int, RankClusterInfo> const& cluster_info,
    Statistics stats
  ) : comm_(comm.clone()),
      handle_(comm_.template registerInstanceCollective<ThisType>(this)),
      pd_(pd),
      clusterer_(clusterer),
      global_max_clusters_(global_max_clusters),
      cluster_info_(cluster_info),
      stats_(stats),
      config_(config)
  {
    if (clusterer_) {
      clusterer_->remapClusterIDs(
        ClusterSummarizerUtil::buildLocalToGlobalClusterIDMap(
          comm_.getRank(), global_max_clusters_, clusterer_->clusters()
        )
      );
    }
  }

  struct Candidate {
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

  struct LockToken {
    int requester_rank = -1;
    std::uint64_t sequence = 0;

    template <typename SerializerT>
    void serialize(SerializerT& s) {
      s | requester_rank;
      s | sequence;
    }

    bool operator==(LockToken const& other) const {
      return requester_rank == other.requester_rank and sequence == other.sequence;
    }

    bool operator!=(LockToken const& other) const {
      return not (*this == other);
    }

    bool valid() const {
      return requester_rank >= 0;
    }
  };

  struct PendingLockRequest {
    LockToken token = {};
    double priority = 0.0;

    bool operator<(PendingLockRequest const& other) const {
      if (priority != other.priority) {
        return priority > other.priority;
      }
      if (token.requester_rank != other.token.requester_rank) {
        return token.requester_rank < other.token.requester_rank;
      }
      return token.sequence < other.token.sequence;
    }
  };

  /// A grant that arrived while this rank was locked, to act on once released
  struct DeferredGrant {
    LockToken token = {};
    int locked_rank = -1;
    RankClusterInfo locked_rank_info = {};
  };

  struct ActiveLockRequest {
    LockToken token = {};
    int target_rank = -1;
    bool waiting_for_grant = false;
    bool waiting_for_transaction = false;
  };

  /**
   * @brief Whether a transfer improves the pair, maximum first then total
   *
   * vt accepts any transfer that does not raise the pair maximum, which lets it
   * step sideways out of a local optimum. vt can do that safely because it
   * proposes once per iteration; run() keeps proposing until it is stuck, so a
   * flat sideways step here could cycle forever. Requiring the total to fall
   * whenever the maximum is unchanged makes (maximum, total) a potential that
   * strictly decreases on every accepted transfer, so over a finite set of
   * cluster placements the loop must terminate.
   */
  static bool pairImproves(
    double src_before, double src_after, double dst_before, double dst_after
  ) {
    auto const max_before = std::max(src_before, dst_before);
    auto const max_after = std::max(src_after, dst_after);
    if (max_after != max_before) {
      return max_after < max_before;
    }
    return src_after + dst_after < src_before + dst_before;
  }

  Candidate evaluateSwapCandidate(
    int this_rank,
    RankClusterInfo const& this_rank_info,
    RankUpdateContext const& this_ctx,
    int dst_rank,
    RankClusterInfo const& dst_info,
    RankUpdateContext const& dst_ctx,
    std::unordered_map<int, double> const& before_work,
    int give_gid,
    int recv_gid
  ) const {
    Candidate c{};
    c.dst_rank = dst_rank;
    c.give_cluster_gid = give_gid;
    c.recv_cluster_gid = recv_gid;

    auto const& local_cluster_summaries = this_rank_info.cluster_summaries;

    TaskClusterSummaryInfo to_add_this{};
    TaskClusterSummaryInfo to_remove_this{};
    TaskClusterSummaryInfo to_add_dst{};
    TaskClusterSummaryInfo to_remove_dst{};

    if (give_gid != -1) {
      to_remove_this = to_add_dst = local_cluster_summaries.at(give_gid);
    }
    if (recv_gid != -1) {
      to_add_this = to_remove_dst = dst_info.cluster_summaries.at(recv_gid);
    }

    if (
      config_.hasMemoryInfo() and
      not WorkModelCalculator::checkMemoryFitUpdate(
        config_, this_ctx, this_rank_info, to_add_this, to_remove_this
      )
    ) {
      c.improvement = -std::numeric_limits<double>::infinity();
      return c;
    }

    if (
      config_.hasMemoryInfo() and
      not WorkModelCalculator::checkMemoryFitUpdate(
        config_, dst_ctx, dst_info, to_add_dst, to_remove_dst
      )
    ) {
      c.improvement = -std::numeric_limits<double>::infinity();
      return c;
    }

    c.this_work_breakdown_after = WorkModelCalculator::computeWorkUpdateSummary(
      config_, this_ctx, this_rank_info, to_add_this, to_remove_this
    );
    c.this_work_after = WorkModelCalculator::computeWork(
      config_.work_model_, c.this_work_breakdown_after
    );

    c.dst_work_breakdown_after = WorkModelCalculator::computeWorkUpdateSummary(
      config_, dst_ctx, dst_info, to_add_dst, to_remove_dst
    );
    c.dst_work_after = WorkModelCalculator::computeWork(
      config_.work_model_, c.dst_work_breakdown_after
    );

    c.this_work_before = before_work.at(this_rank);
    c.dst_work_before = before_work.at(dst_rank);
    double w_max_0 = std::max(c.this_work_before, c.dst_work_before);
    double w_max_new = std::max(c.this_work_after, c.dst_work_after);
    c.improvement = w_max_0 - w_max_new;
    c.total_improvement =
      (c.this_work_before + c.dst_work_before) -
      (c.this_work_after + c.dst_work_after);

    return c;
  }

  /**
   * @brief Visit every give/take combination for one destination
   *
   * Gives are considered before takes so an overloaded rank sheds work first.
   * The visitor returns false to stop the walk early.
   */
  template <typename VisitorT>
  void forEachSwapCandidate(
    int dst_rank, RankClusterInfo const& dst_info, VisitorT&& visit
  ) const {
    int const this_rank = comm_.getRank();
    RankClusterInfo const& this_rank_info = cluster_info_.at(this_rank);

    // O(clusters) each; building them per candidate is what made a swap
    // search quadratic in the number of clusters
    auto const this_ctx =
      WorkModelCalculator::makeRankUpdateContext(this_rank_info);
    auto const dst_ctx = WorkModelCalculator::makeRankUpdateContext(dst_info);

    std::unordered_map<int, double> before_work;
    before_work[this_rank] = WorkModelCalculator::computeWork(
      config_.work_model_, this_rank_info.rank_breakdown
    );
    before_work[dst_rank] = WorkModelCalculator::computeWork(
      config_.work_model_, dst_info.rank_breakdown
    );

    auto evaluate = [&](int give_gid, int recv_gid) {
      return evaluateSwapCandidate(
        this_rank, this_rank_info, this_ctx, dst_rank, dst_info, dst_ctx,
        before_work, give_gid, recv_gid
      );
    };

    for (auto const& [give_gid, give_summary] : this_rank_info.cluster_summaries) {
      if (not visit(evaluate(give_gid, -1))) {
        return;
      }
      for (auto const& [recv_gid, recv_summary] : dst_info.cluster_summaries) {
        if (not visit(evaluate(give_gid, recv_gid))) {
          return;
        }
      }
    }

    for (auto const& [recv_gid, recv_summary] : dst_info.cluster_summaries) {
      if (not visit(evaluate(-1, recv_gid))) {
        return;
      }
    }
  }

  /**
   * @brief The best combination for one destination
   *
   * Exhaustive, so it is only run once the destination is locked and its info
   * is known to be up to date.
   */
  /// Rank candidates the way pairImproves does: maximum first, then total
  static bool isBetterCandidate(Candidate const& a, Candidate const& b) {
    if (a.improvement != b.improvement) {
      return a.improvement > b.improvement;
    }
    return a.total_improvement > b.total_improvement;
  }

  /// A candidate that loses to anything, including a non-improving one
  static Candidate worstCandidate(int dst_rank) {
    Candidate c{};
    c.dst_rank = dst_rank;
    c.improvement = -std::numeric_limits<double>::infinity();
    c.total_improvement = -std::numeric_limits<double>::infinity();
    return c;
  }

  Candidate findBestSwapCandidateForTarget(
    int dst_rank,
    RankClusterInfo const& dst_info
  ) const {
    auto best = worstCandidate(dst_rank);

    if (dst_rank <= comm_.getRank()) {
      return best;
    }

    forEachSwapCandidate(dst_rank, dst_info, [&best](Candidate candidate) {
      if (isBetterCandidate(candidate, best)) {
        best = std::move(candidate);
      }
      return true;
    });

    return best;
  }

  /**
   * @brief The first improving combination for one destination
   *
   * A cheap screen over possibly out-of-date info, used only to decide which
   * rank is worth locking. The improvement it reports is an approximation that
   * serves as the lock priority, not a value we commit to.
   */
  Candidate screenSwapCandidateForTarget(
    int dst_rank,
    RankClusterInfo const& dst_info
  ) const {
    auto found = worstCandidate(dst_rank);

    if (dst_rank <= comm_.getRank()) {
      return found;
    }

    forEachSwapCandidate(dst_rank, dst_info, [&found](Candidate candidate) {
      if (candidate.isImproving()) {
        found = std::move(candidate);
        return false;
      }
      return true;
    });

    return found;
  }

  /**
   * @brief Pick which destination to lock next
   *
   * Screens each candidate destination and keeps the most promising, without
   * exhaustively costing any of them.
   */
  Candidate findSwapTarget() {
    int const this_rank = this->comm_.getRank();

    auto best = worstCandidate(-1);
    for (auto const& [dst_rank, dst_info] : cluster_info_) {
      if (dst_rank <= this_rank) {
        continue;
      }
      auto candidate = screenSwapCandidateForTarget(dst_rank, dst_info);
      if (isBetterCandidate(candidate, best)) {
        best = std::move(candidate);
      }
    }

    if (not best.isImproving()) {
      COMM_LOG(::comm::util::loadBalancerComponent(), normal, "StrictClusterTransfer: no swap candidates\n");
      return Candidate{};
    }

    COMM_LOG(
      ::comm::util::loadBalancerComponent(), normal,
      "StrictClusterTransfer: screened candidate dst_rank={} give_gid={} recv_gid={} "
      "this_work_before={:.2f} this_work_after={:.2f} dst_work_before={:.2f} "
      "dst_work_after={:.2f} improvement={:.2f}\n",
      best.dst_rank, best.give_cluster_gid, best.recv_cluster_gid,
      best.this_work_before, best.this_work_after, best.dst_work_before,
      best.dst_work_after, best.improvement
    );

    return best;
  }

  void run() {
    // Drive our own transfers first. Lock requests from other ranks are served
    // by the handlers as messages arrive during the waits below, so there is no
    // leading drain here: polling to quiescence before doing any work would
    // retire the termination detector and strand every later request.
    while (true) {
      auto best = findSwapTarget();
      if (not best.isImproving()) {
        break;
      }

      COMM_LOG(
        ::comm::util::loadBalancerComponent(), normal,
        "StrictClusterTransfer: requesting lock for dst_rank={} "
        "anticipated improvement={:.2f}\n",
        best.dst_rank, best.improvement
      );

      requestRemoteLock(best.dst_rank, best.improvement);
      while (active_lock_request_.has_value() and comm_.poll()) {
        tryGrantNextLock();
      }

      // Everyone else finished before our request was answered
      if (active_lock_request_.has_value()) {
        COMM_LOG(
          ::comm::util::loadBalancerComponent(), normal,
          "StrictClusterTransfer: quiesced with a lock request outstanding\n"
        );
        break;
      }

      // A rejection means the destination's live state did not match what we
      // proposed against, so stop rather than re-deriving the same candidate
      if (transaction_status_ == TransactionStatus::Rejected) {
        break;
      }
    }

    // Keep serving other ranks until everyone is done
    while (this->comm_.poll()) {
      tryGrantNextLock();
    }
  }

  void requestRemoteLock(int dst_rank, double priority) {
    vt_lb_assert(
      not active_lock_request_.has_value(),
      "Only one active strict lock request is allowed per rank"
    );

    LockToken token{comm_.getRank(), next_lock_sequence_++};
    active_lock_request_ = ActiveLockRequest{token, dst_rank, true, false};
    transaction_status_ = TransactionStatus::Pending;
    handle_[dst_rank].template send<&ThisType::requestLock>(token, priority);
  }

  void requestLock(LockToken token, double priority) {
    pending_lock_requests_.insert(PendingLockRequest{token, priority});
    tryGrantNextLock();
  }

  void lockGranted(
    LockToken token,
    int locked_rank,
    RankClusterInfo locked_rank_info
  ) {
    if (
      not active_lock_request_.has_value() or
      token != active_lock_request_->token or
      locked_rank != active_lock_request_->target_rank
    ) {
      handle_[locked_rank].template send<&ThisType::releaseLock>(token);
      return;
    }

    // We are serving another rank's transaction, which was validated against
    // state that acting on this grant would mutate. Wait for the release.
    if (is_locked_) {
      deferred_grant_ = DeferredGrant{token, locked_rank, locked_rank_info};
      return;
    }

    actOnLockGrant(token, locked_rank, locked_rank_info);
  }

  void actOnLockGrant(
    LockToken token,
    int locked_rank,
    RankClusterInfo const& locked_rank_info
  ) {
    // The locked rank's own view supersedes whatever we had propagated, so
    // record it before deciding: otherwise a fruitless lock is requested again
    // on the next pass and run() never makes progress
    cluster_info_[locked_rank] = locked_rank_info;

    auto best = findBestSwapCandidateForTarget(locked_rank, locked_rank_info);
    if (not best.isImproving()) {
      handle_[locked_rank].template send<&ThisType::releaseLock>(token);
      active_lock_request_.reset();
      pending_candidate_.reset();
      return;
    }

    TaskClusterSummaryInfo give_cluster_summary{};
    if (best.give_cluster_gid != -1) {
      give_cluster_summary =
        cluster_info_.at(comm_.getRank()).cluster_summaries.at(best.give_cluster_gid);
    }

    pending_candidate_ = best;
    // migrateCluster drops the local entry, so keep it for the destination view
    pending_give_summary_ = give_cluster_summary;
    active_lock_request_->waiting_for_grant = false;
    active_lock_request_->waiting_for_transaction = true;
    transaction_status_ = TransactionStatus::Pending;

    migrateCluster(
      locked_rank,
      token,
      best.give_cluster_gid,
      give_cluster_summary,
      best.recv_cluster_gid,
      false,
      best.this_work_before,
      best.this_work_after
    );
  }

  void releaseLock(LockToken token) {
    if (not is_locked_ or token != current_lock_token_) {
      return;
    }

    is_locked_ = false;
    current_lock_token_ = {};

    if (deferred_grant_.has_value()) {
      auto const grant = *deferred_grant_;
      deferred_grant_.reset();
      actOnLockGrant(grant.token, grant.locked_rank, grant.locked_rank_info);
      return;
    }

    tryGrantNextLock();
  }

  void tryGrantNextLock() {
    if (is_locked_ or hasTentativeLocalTransaction() or pending_lock_requests_.empty()) {
      return;
    }

    auto iter = pending_lock_requests_.begin();
    auto request = *iter;
    pending_lock_requests_.erase(iter);

    auto const this_rank = comm_.getRank();
    current_lock_token_ = request.token;
    is_locked_ = true;

    handle_[request.token.requester_rank].template send<&ThisType::lockGranted>(
      request.token,
      this_rank,
      cluster_info_.at(this_rank)
    );
  }

  /// A rank's cluster info as currently known here
  RankClusterInfo const& rankInfo(int rank) const {
    return cluster_info_.at(rank);
  }

  /// This rank's incrementally-maintained cluster info
  RankClusterInfo const& thisRankInfo() const {
    return rankInfo(comm_.getRank());
  }

  void migrateCluster(
    int const rank,
    LockToken token,
    int cluster_gid,
    TaskClusterSummaryInfo cluster_gid_summary,
    int request_cluster_gid,
    bool sending_requested_cluster = false,
    double src_work_before = 0.0,
    double src_work_after = 0.0
  ) {
    vt_lb_assert(
      clusterer_ != nullptr,
      "Clusterer must be initialized to migrate clusters"
    );

    std::vector<model::Task> tasks_to_migrate;
    std::vector<model::Edge> edges_to_migrate;
    std::set<model::SharedBlockType> shared_blocks_id_set;
    std::vector<model::SharedBlock> shared_blocks_to_migrate;

    if (cluster_gid != -1) {
      for (auto const& [task_id, task_cluster_id] : clusterer_->taskToCluster()) {
        if (task_cluster_id == cluster_gid) {
          auto const* task = pd_.getTask(task_id);
          vt_lb_assert(task != nullptr, "Task must exist locally to migrate");
          tasks_to_migrate.push_back(*task);

          for (auto& edge : pd_.getCommunicationsRef()) {
            if (edge.getFrom() == task->getId() || edge.getTo() == task->getId()) {
              if (edge.getFrom() == task->getId()) {
                edge.setFromRank(rank);
              }
              if (edge.getTo() == task->getId()) {
                edge.setToRank(rank);
              }
              edges_to_migrate.push_back(edge);
            }
          }

          for (auto const& sb_id : task->getSharedBlocks()) {
            if (shared_blocks_id_set.find(sb_id) == shared_blocks_id_set.end()) {
              shared_blocks_id_set.insert(sb_id);
              shared_blocks_to_migrate.push_back(*pd_.getSharedBlock(sb_id));
            }
          }

          pd_.eraseTask(task->getId());
        }
      }

      outgoingCluster(cluster_gid, cluster_gid_summary);
    }

    handle_[rank].template send<&ThisType::migrationClusterHandler>(
      comm_.getRank(), token, cluster_gid, cluster_gid_summary,
      tasks_to_migrate, edges_to_migrate, shared_blocks_to_migrate,
      request_cluster_gid, sending_requested_cluster, src_work_before,
      src_work_after
    );
  }

  void migrationClusterHandler(
    int from_rank,
    LockToken token,
    int cluster_gid,
    TaskClusterSummaryInfo cluster_gid_summary,
    std::vector<model::Task> const& tasks,
    std::vector<model::Edge> const& edges,
    std::vector<model::SharedBlock> const& shared_blocks,
    int request_cluster_gid,
    bool sending_requested_cluster,
    double src_work_before,
    double src_work_after
  ) {
    bool accept =
      sending_requested_cluster ||
      acceptIncomingClusterSwap(
        from_rank, token, cluster_gid, cluster_gid_summary, request_cluster_gid,
        src_work_before, src_work_after
      );

    if (accept) {
      std::vector<model::TaskType> task_ids;
      for (auto const& task : tasks) {
        pd_.addTask(task);
        task_ids.push_back(task.getId());
      }

      for (auto const& edge : edges) {
        model::Edge e = edge;
        if (pd_.getTask(e.getFrom()) != nullptr) {
          e.setFromRank(comm_.getRank());
        }
        if (pd_.getTask(e.getTo()) != nullptr) {
          e.setToRank(comm_.getRank());
        }
        pd_.addCommunication(e);
      }

      for (auto const& sb : shared_blocks) {
        if (!pd_.hasSharedBlock(sb.getId())) {
          pd_.addSharedBlock(sb);
        }
      }

      if (cluster_gid != -1) {
        clusterer_->addCluster(task_ids, cluster_gid);
        incomingCluster(cluster_gid, cluster_gid_summary);
      }

      if (request_cluster_gid != -1) {
        auto iter =
          cluster_info_.at(this->comm_.getRank()).cluster_summaries.find(
            request_cluster_gid
          );
        vt_lb_assert(
          iter != cluster_info_.at(this->comm_.getRank()).cluster_summaries.end(),
          "request_cluster_gid not found in local summaries"
        );
        migrateCluster(from_rank, token, request_cluster_gid, iter->second, -1, true);
      } else if (sending_requested_cluster) {
        transactionComplete(token, TransactionStatus::Accepted);
      } else {
        handle_[from_rank].template send<&ThisType::clusterAccepted>(token, cluster_gid);
      }
    } else {
      handle_[from_rank].template send<&ThisType::sendBackClusterHandler>(
        token, cluster_gid, cluster_gid_summary, tasks
      );
    }
  }

  void clusterAccepted(LockToken token, [[maybe_unused]] int cluster_gid) {
    transactionComplete(token, TransactionStatus::Accepted);
  }

  void sendBackClusterHandler(
    LockToken token,
    int cluster_gid,
    TaskClusterSummaryInfo cluster_gid_summary,
    std::vector<model::Task> const& tasks
  ) {
    for (auto const& task : tasks) {
      pd_.addTask(task);
      for (auto& edge : pd_.getCommunicationsRef()) {
        if (edge.getFrom() == task.getId() || edge.getTo() == task.getId()) {
          if (edge.getFrom() == task.getId()) {
            edge.setFromRank(comm_.getRank());
          }
          if (edge.getTo() == task.getId()) {
            edge.setToRank(comm_.getRank());
          }
        }
      }
    }

    // A receive-only swap sends nothing, so there is nothing to restore
    if (cluster_gid != -1) {
      incomingCluster(cluster_gid, cluster_gid_summary);
    }
    transactionComplete(token, TransactionStatus::Rejected);
  }

  void transactionComplete(LockToken token, TransactionStatus status) {
    if (
      not active_lock_request_.has_value() or
      token != active_lock_request_->token or
      not active_lock_request_->waiting_for_transaction
    ) {
      return;
    }

    transaction_status_ = status;

    if (status == TransactionStatus::Accepted and pending_candidate_.has_value()) {
      auto const this_rank = comm_.getRank();
      auto const& best = *pending_candidate_;
      auto& ci_r = cluster_info_[this_rank];
      auto& ci_d = cluster_info_[best.dst_rank];

      ci_r.rank_breakdown = best.this_work_breakdown_after;
      ci_d.rank_breakdown = best.dst_work_breakdown_after;

      if (best.give_cluster_gid != -1) {
        ci_d.cluster_summaries[best.give_cluster_gid] = pending_give_summary_;
        ci_r.cluster_summaries.erase(best.give_cluster_gid);
      }

      if (best.recv_cluster_gid != -1) {
        if (
          auto it = ci_d.cluster_summaries.find(best.recv_cluster_gid);
          it != ci_d.cluster_summaries.end()
        ) {
          ci_r.cluster_summaries[best.recv_cluster_gid] = it->second;
          ci_d.cluster_summaries.erase(it);
        }
      }
    }

    handle_[active_lock_request_->target_rank].template send<&ThisType::releaseLock>(
      token
    );
    active_lock_request_.reset();
    pending_candidate_.reset();
    tryGrantNextLock();
  }

  void outgoingCluster(
    int cluster_gid,
    TaskClusterSummaryInfo cluster_gid_summary
  ) {
    auto& info = cluster_info_[this->comm_.getRank()];
    auto iter = info.cluster_summaries.find(cluster_gid);
    vt_lb_assert(
      iter != info.cluster_summaries.end(),
      "StrictClusterTransfer::outgoingCluster: cluster_gid not found in local summaries"
    );
    // Must be computed against the pre-swap summaries: the calculator reclassifies
    // edges and shared blocks by comparing local membership before and after
    auto const new_breakdown = WorkModelCalculator::computeWorkUpdateSummary(
      config_,
      info, {}, cluster_gid_summary
    );
    info.cluster_summaries.erase(iter);
    info.rank_breakdown = new_breakdown;
  }

  void incomingCluster(
    int cluster_gid,
    TaskClusterSummaryInfo cluster_gid_summary
  ) {
    vt_lb_assert(
      cluster_gid != -1,
      "StrictClusterTransfer::incomingCluster: cluster_gid must be a real cluster"
    );
    auto& info = cluster_info_[this->comm_.getRank()];
    // Must be computed against the pre-swap summaries; see outgoingCluster
    auto const new_breakdown = WorkModelCalculator::computeWorkUpdateSummary(
      config_,
      info, cluster_gid_summary, {}
    );
    info.cluster_summaries[cluster_gid] = cluster_gid_summary;
    info.rank_breakdown = new_breakdown;
  }

  bool acceptIncomingClusterSwap(
    int from_rank,
    LockToken token,
    [[maybe_unused]] int give_cluster_gid,
    TaskClusterSummaryInfo const& give_cluster_gid_summary,
    int recv_cluster_gid,
    double src_work_before,
    double src_work_after
  ) {
    if (
      not is_locked_ or
      token != current_lock_token_ or
      from_rank != current_lock_token_.requester_rank
    ) {
      return false;
    }

    auto const this_rank = this->comm_.getRank();
    auto const& this_rank_info = cluster_info_.at(this_rank);

    bool contains_cluster =
      this_rank_info.cluster_summaries.find(recv_cluster_gid) !=
      this_rank_info.cluster_summaries.end();
    bool has_cluster_or_null = recv_cluster_gid == -1 || contains_cluster;
    if (!has_cluster_or_null) {
      return false;
    }

    TaskClusterSummaryInfo recv_cluster_summary{};
    if (recv_cluster_gid != -1) {
      recv_cluster_summary = this_rank_info.cluster_summaries.at(recv_cluster_gid);
    }

    if (
      config_.hasMemoryInfo() &&
      !WorkModelCalculator::checkMemoryFitUpdate(
        config_, this_rank_info, give_cluster_gid_summary, recv_cluster_summary
      )
    ) {
      return false;
    }

    auto new_bd = WorkModelCalculator::computeWorkUpdateSummary(
      config_,
      this_rank_info, give_cluster_gid_summary, recv_cluster_summary
    );

    // Our own work is the authoritative "before"; the requester's view of it
    // may be stale, which is the whole reason for re-checking here
    auto const dst_work_before = WorkModelCalculator::computeWork(
      config_.work_model_, this_rank_info.rank_breakdown
    );
    auto const dst_work_after =
      WorkModelCalculator::computeWork(config_.work_model_, new_bd);

    bool const accept = pairImproves(
      src_work_before, src_work_after, dst_work_before, dst_work_after
    );

    COMM_LOG(
      ::comm::util::loadBalancerComponent(), normal,
      "StrictClusterTransfer::acceptIncomingClusterSwap cluster_gid={}, "
      "has_cluster_or_null={}, src={:.2f}->{:.2f}, dst={:.2f}->{:.2f}, accept={}\n",
      recv_cluster_gid, has_cluster_or_null, src_work_before, src_work_after,
      dst_work_before, dst_work_after, accept
    );

    return accept;
  }

  /// Whether a lock this rank asked for is still unresolved
  bool hasOutstandingLockRequest() const {
    return active_lock_request_.has_value();
  }

  bool hasTentativeLocalTransaction() const {
    return active_lock_request_.has_value() and
      active_lock_request_->waiting_for_transaction;
  }

private:
  CommT comm_;
  HandleType handle_;
  model::PhaseData& pd_;
  Clusterer* clusterer_ = nullptr;
  int global_max_clusters_ = 0;
  std::unordered_map<int, RankClusterInfo> cluster_info_;
  Statistics stats_;
  TransactionStatus transaction_status_ = TransactionStatus::Pending;
  bool is_locked_ = false;
  LockToken current_lock_token_ = {};
  std::set<PendingLockRequest> pending_lock_requests_;
  std::optional<ActiveLockRequest> active_lock_request_;
  std::optional<DeferredGrant> deferred_grant_;
  std::optional<Candidate> pending_candidate_;
  TaskClusterSummaryInfo pending_give_summary_ = {};
  std::uint64_t next_lock_sequence_ = 1;
  Configuration const& config_;
};

} /* end namespace vt_lb::algo::temperedlb */

#endif /*INCLUDED_VT_LB_ALGO_TEMPEREDLB_STRICT_CLUSTER_TRANSFER_H*/
