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

// 排序键结构，支持多列排序
struct SortKey {
    TabCol col;
    bool is_desc;
    
    SortKey(TabCol col_, bool is_desc_) : col(col_), is_desc(is_desc_) {}
};

class SortExecutor : public AbstractExecutor {
   private:
    std::unique_ptr<AbstractExecutor> prev_;
    std::vector<SortKey> sort_keys_;           // 支持多个排序键
    std::vector<ColMeta> sort_col_metas_;      // 排序列的元数据
    
    // 存储所有记录用于排序
    std::vector<std::unique_ptr<RmRecord>> sorted_records_;
    size_t current_index_;                     // 当前返回记录的索引
    bool is_sorted_;                          // 是否已经完成排序
    bool is_end_;                             // 是否到达末尾
    
    // LIMIT支持
    bool has_limit_;                          // 是否有LIMIT限制
    size_t limit_count_;                      // LIMIT数量
    size_t returned_count_;                   // 已返回的记录数

   public:
    // 单列排序构造函数（保持向后兼容SortPlan）
    SortExecutor(std::unique_ptr<AbstractExecutor> prev, TabCol sel_col, bool is_desc) 
        : prev_(std::move(prev)), current_index_(0), is_sorted_(false), is_end_(false),
          has_limit_(false), limit_count_(0), returned_count_(0) {
        sort_keys_.emplace_back(sel_col, is_desc);
        sort_col_metas_.push_back(prev_->get_col_offset(sel_col));
    }
    
    // 多列排序构造函数
    SortExecutor(std::unique_ptr<AbstractExecutor> prev, const std::vector<SortKey>& sort_keys)
        : prev_(std::move(prev)), sort_keys_(sort_keys), current_index_(0), is_sorted_(false), is_end_(false),
          has_limit_(false), limit_count_(0), returned_count_(0) {
        for (const auto& key : sort_keys_) {
            sort_col_metas_.push_back(prev_->get_col_offset(key.col));
        }
    }
    
    // 带LIMIT的构造函数
    SortExecutor(std::unique_ptr<AbstractExecutor> prev, const std::vector<SortKey>& sort_keys, size_t limit)
        : prev_(std::move(prev)), sort_keys_(sort_keys), current_index_(0), is_sorted_(false), is_end_(false),
          has_limit_(true), limit_count_(limit), returned_count_(0) {
        for (const auto& key : sort_keys_) {
            sort_col_metas_.push_back(prev_->get_col_offset(key.col));
        }
    }
    
    void beginTuple() override {
        if (!is_sorted_) {
            loadAndSortAllRecords();
            is_sorted_ = true;
        }
        current_index_ = 0;
        returned_count_ = 0;
        is_end_ = sorted_records_.empty() || (has_limit_ && limit_count_ == 0);
    }

    void nextTuple() override {
        if (!is_end_) {
            current_index_++;
            returned_count_++;
            
            // 检查是否到达末尾或超过LIMIT
            if (current_index_ >= sorted_records_.size() || 
                (has_limit_ && returned_count_ >= limit_count_)) {
                is_end_ = true;
            }
        }
    }

    std::unique_ptr<RmRecord> Next() override {
        if (is_end_ || current_index_ >= sorted_records_.size()) {
            return nullptr;
        }
        
        // 检查LIMIT限制
        if (has_limit_ && returned_count_ >= limit_count_) {
            return nullptr;
        }
        
        // 复制当前记录并返回
        const auto& current_record = sorted_records_[current_index_];
        auto result = std::make_unique<RmRecord>(current_record->size);
        memcpy(result->data, current_record->data, current_record->size);
        
        return result;
    }
    
    bool is_end() const override {
        return is_end_;
    }

    Rid &rid() override { return _abstract_rid; }
    
    const std::vector<ColMeta>& cols() const override {
        return prev_->cols();
    }
    
    size_t tupleLen() const override {
        return prev_->tupleLen();
    }
    
    std::string getType() override {
        return "SortExecutor";
    }
    
    // 实现AbstractExecutor的get_col_offset方法
    ColMeta get_col_offset(const TabCol &target) override {
        return prev_->get_col_offset(target);
    }

private:
    void loadAndSortAllRecords() {
        // 1. 从子执行器加载所有记录
        prev_->beginTuple();
        while (!prev_->is_end()) {
            auto record = prev_->Next();
            if (record) {
                sorted_records_.push_back(std::move(record));
            }
            prev_->nextTuple();
        }
        
        // 2. 对记录进行排序
        std::sort(sorted_records_.begin(), sorted_records_.end(),
                 [this](const std::unique_ptr<RmRecord>& a, const std::unique_ptr<RmRecord>& b) {
                     return compareRecords(a.get(), b.get());
                 });
        
        // 3. 如果有LIMIT，截断结果集以优化内存使用
        if (has_limit_ && limit_count_ < sorted_records_.size()) {
            sorted_records_.resize(limit_count_);
            sorted_records_.shrink_to_fit();  // 释放多余内存
        }
    }
    
    bool compareRecords(const RmRecord* a, const RmRecord* b) {
        // 按照排序键的顺序逐个比较
        for (size_t i = 0; i < sort_keys_.size(); ++i) {
            const auto& sort_key = sort_keys_[i];
            const auto& col_meta = sort_col_metas_[i];
            
            // 提取两个记录中该列的数据
            const char* a_data = a->data + col_meta.offset;
            const char* b_data = b->data + col_meta.offset;
            
            // 使用ix_compare比较两个值
            int cmp_result = ix_compare(a_data, b_data, col_meta.type, col_meta.len);
            
            if (cmp_result != 0) {
                // 如果是降序，反转比较结果
                if (sort_key.is_desc) {
                    return cmp_result > 0;
                } else {
                    return cmp_result < 0;
                }
            }
            // 如果当前列相等，继续比较下一列
        }
        
        // 所有列都相等
        return false;
    }
};