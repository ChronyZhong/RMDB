/* Copyright (c) 2023 Renmin University of China
RMDB is licensed under Mulan PSL v2.
You can use this software according to the terms and conditions of the Mulan PSL v2.
You may obtain a copy of Mulan PSL v2 at:
        http://license.coscl.org.cn/MulanPSL2
THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
See the Mulan PSL v2 for more details. */

#include "transaction_manager.h"
#include "record/rm_file_handle.h"
#include "system/sm_manager.h"
#include <optional>

std::unordered_map<txn_id_t, Transaction *> TransactionManager::txn_map = {};

// 获取版本链
std::optional<VersionUndoLink> TransactionManager::GetVersionLink(Rid rid)
{
    std::shared_lock<std::shared_mutex> lock(version_info_mutex_);
    auto page_iter = version_info_.find(rid.page_no);
    if (page_iter == version_info_.end())
        return std::nullopt;
    auto &page_info = page_iter->second;
    std::shared_lock<std::shared_mutex> page_lock(page_info->mutex_);
    auto slot_iter = page_info->prev_version_.find(rid.slot_no);
    if (slot_iter == page_info->prev_version_.end())
        return std::nullopt;
    return slot_iter->second;
}

// 更新版本链
bool TransactionManager::UpdateVersionLink(Rid rid, std::optional<VersionUndoLink> prev_version,
                                           std::function<bool(std::optional<VersionUndoLink>)> &&check)
{
    std::shared_ptr<PageVersionInfo> page_info;
    {
        std::unique_lock<std::shared_mutex> lock(version_info_mutex_);
        auto page_iter = version_info_.find(rid.page_no);
        if (page_iter == version_info_.end())
        {
            page_info = std::make_shared<PageVersionInfo>();
            version_info_[rid.page_no] = page_info;
        }
        else
        {
            page_info = page_iter->second;
        }
    }
    std::unique_lock<std::shared_mutex> page_lock(page_info->mutex_);
    auto &slot_map = page_info->prev_version_;
    std::optional<VersionUndoLink> old = std::nullopt;
    auto slot_iter = slot_map.find(rid.slot_no);
    if (slot_iter != slot_map.end())
        old = slot_iter->second;
    if (check && !check(old))
        return false;
    if (prev_version.has_value())
    {
        slot_map[rid.slot_no] = *prev_version;
    }
    else
    {
        slot_map.erase(rid.slot_no);
    }
    return true;
}

// 获取撤销日志
std::optional<UndoLog> TransactionManager::GetUndoLogOptional(UndoLink link)
{
    auto txn_iter = txn_map.find(link.prev_txn_);
    if (txn_iter == txn_map.end() || txn_iter->second == nullptr)
        return std::nullopt;
    Transaction *txn = txn_iter->second;
    size_t idx = static_cast<size_t>(link.prev_log_idx_);
    if (idx >= txn->GetUndoLogNum())
        return std::nullopt;
    return txn->GetUndoLog(idx);
}

/**
 * @description: 事务的开始方法
 * @return {Transaction*} 开始事务的指针
 * @param {Transaction*} txn 事务指针，空指针代表需要创建新事务，否则开始已有事务
 * @param {LogManager*} log_manager 日志管理器指针
 */
Transaction * TransactionManager::begin(Transaction* txn, LogManager* log_manager) {
    // 1. 判断传入事务参数是否为空指针
    if (txn == nullptr) {
        // 2. 如果为空指针，创建新事务
        txn_id_t new_txn_id = next_txn_id_.fetch_add(1);
        IsolationLevel isolation_level = IsolationLevel::SERIALIZABLE; // 可根据需要调整
        txn = new Transaction(new_txn_id, isolation_level);
        // MVCC: 分配时间戳
        timestamp_t start_ts = next_timestamp_.fetch_add(1);
        txn->set_start_ts(start_ts);
    }
    // 3. 把开始事务加入到全局事务表中
    {
        std::lock_guard<std::mutex> lock(latch_);
        txn_map[txn->get_transaction_id()] = txn;
    }
    // 4. 返回当前事务指针
    return txn;
}

/**
 * @description: 事务的提交方法
 * @param {Transaction*} txn 需要提交的事务
 * @param {LogManager*} log_manager 日志管理器指针
 */
void TransactionManager::commit(Transaction* txn, LogManager* log_manager) {
    if (concurrency_mode_ != ConcurrencyMode::MVCC) return;
    timestamp_t commit_ts = next_timestamp_.fetch_add(1);
    txn->set_state(TransactionState::COMMITTED);
    txn->set_commit_ts(commit_ts);
    last_commit_ts_ = commit_ts;
    auto write_set = txn->get_write_set();
    for (auto wr : *write_set) {
        Rid rid = wr->GetRid();
        auto vlink = GetVersionLink(rid);
        if (vlink.has_value() && vlink->in_progress_) {
            VersionUndoLink committed_link = *vlink;
            committed_link.in_progress_ = false;
            UpdateVersionLink(rid, committed_link);
        }
    }

}

/**
 * @description: 事务的终止（回滚）方法
 * @param {Transaction *} txn 需要回滚的事务
 * @param {LogManager} *log_manager 日志管理器指针
 */
void TransactionManager::abort(Transaction * txn, LogManager *log_manager) {
    if (concurrency_mode_ != ConcurrencyMode::MVCC) return;
    auto write_set = txn->get_write_set();
    for (auto it = write_set->rbegin(); it != write_set->rend(); ++it) {
        WriteRecord *wr = *it;
        const std::string &tab_name = wr->GetTableName();
        Rid rid = wr->GetRid();
        WType wtype = wr->GetWriteType();
        auto &fhs = sm_manager_->fhs_;
        auto fh_iter = fhs.find(tab_name);
        if (fh_iter == fhs.end()) continue;
        RmFileHandle *fh = fh_iter->second.get();
        if (wtype == WType::INSERT_TUPLE) {
            fh->delete_record(rid, nullptr);
            UpdateVersionLink(rid, std::nullopt);
        } else if (wtype == WType::DELETE_TUPLE || wtype == WType::UPDATE_TUPLE) {
            auto vlink = GetVersionLink(rid);
            if (vlink.has_value()) {
                UndoLink prev = vlink->prev_;
                auto undo_opt = GetUndoLogOptional(prev);
                if (undo_opt.has_value()) {
                    const UndoLog &ulog = *undo_opt;
                    if (!ulog.is_deleted_) {
                        fh->update_record(rid, (char*)ulog.tuple_.data(), nullptr);
                    } else {
                        fh->delete_record(rid, nullptr);
                    }
                    UpdateVersionLink(rid, VersionUndoLink{ulog.prev_version_, false});
                }
            }
        }
    }
    // 无锁实现，不做任何锁释放
    txn->set_state(TransactionState::ABORTED);
}

