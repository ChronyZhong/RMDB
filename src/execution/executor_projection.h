/* Copyright (c) 2023 Renmin University of China
RMDB is licensed under Mulan PSL v2.
You can use this software according to the terms and conditions of the Mulan PSL v2.
You may obtain a copy of Mulan PSL v2 at:
        http://license.coscl.org.cn/MulanPSL2
THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
See the Mulan PSL v2 for more details. */

#pragma once
#include "execution_defs.h"
#include "execution_manager.h"
#include "executor_abstract.h"
#include "index/ix.h"
#include "system/sm.h"

class ProjectionExecutor : public AbstractExecutor {
   private:
    std::unique_ptr<AbstractExecutor> prev_;        // 投影节点的儿子节点
    std::vector<ColMeta> cols_;                     // 需要投影的字段
    size_t len_;                                    // 字段总长度
    std::vector<size_t> sel_idxs_;                  

   public:
    ProjectionExecutor(std::unique_ptr<AbstractExecutor> prev, const std::vector<TabCol> &sel_cols) {
        prev_ = std::move(prev);

        size_t curr_offset = 0;
        auto &prev_cols = prev_->cols();
        for (auto &sel_col : sel_cols) {
            auto pos = get_col(prev_cols, sel_col);
            sel_idxs_.push_back(pos - prev_cols.begin());
            auto col = *pos;
            col.offset = curr_offset;
            curr_offset += col.len;
            cols_.push_back(col);
        }
        len_ = curr_offset;
    }

    void beginTuple() override {
        // 调用子节点算子的beginTuple()方法，定位到子节点的第一条结果元组
        prev_->beginTuple();
    }

    void nextTuple() override { prev_->nextTuple(); }


    std::unique_ptr<RmRecord> Next() override {
        // 如果子节点已经到达末尾，返回nullptr
        if (prev_->is_end()) {
            return nullptr;
        }

        // 1. 从子节点获取当前元组
        std::unique_ptr<RmRecord> prev_record = prev_->Next();
        if (prev_record == nullptr) {
            return nullptr;
        }

        // 2. 创建新的结果元组，大小为投影后的总长度
        std::unique_ptr<RmRecord> projected_record = std::make_unique<RmRecord>(len_);

        // 3. 将选中的列从前一个记录复制到新记录中
        auto &prev_cols = prev_->cols();
        for (size_t i = 0; i < sel_idxs_.size(); i++) {
            // ToDo,可以把下面的中间变量优化掉？但是下面写的容易阅读和维护
            // 获取原始列和目标列的元数据
            const auto &prev_col = prev_cols[sel_idxs_[i]];
            const auto &proj_col = cols_[i];
            
            // 从原始记录复制该列的数据到投影记录中
            memcpy(projected_record->data + proj_col.offset, 
                   prev_record->data + prev_col.offset, 
                   proj_col.len);
        }

        // 4. 返回投影后的记录
        return projected_record;
    }

    Rid &rid() override { return _abstract_rid; }

    bool is_end() const { return prev_->is_end(); }

    // 返回投影后的列元数据
    const std::vector<ColMeta> &cols() const override {
        return cols_;
    }

    // 返回投影后元组的长度
    size_t tupleLen() const override {
        return len_;
    }

    // 返回执行器类型
    std::string getType() override {
        return "ProjectionExecutor";
    }
};