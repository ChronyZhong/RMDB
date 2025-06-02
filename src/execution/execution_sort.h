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
#include <sstream>
#include <cstring>
#include <queue>

#define MAX_CHUNK_SIZE 5

class SortExecutor : public AbstractExecutor
{
private:
    std::unique_ptr<AbstractExecutor> prev_;
    std::vector<ColMeta> sort_cols_; // 支持多个键排序
    std::vector<bool> is_desc_;      // 每列的排序方向
    size_t tuple_num;
    std::vector<size_t> used_tuple;
    std::unique_ptr<RmRecord> current_tuple_;
    std::vector<std::unique_ptr<RmRecord>> sorted_records_;
    size_t current_index_;
    size_t len_; // 字段总长度
    bool is_end_;

    // 多列比较函数
    bool compareRecords(const std::unique_ptr<RmRecord> &l_rec, const std::unique_ptr<RmRecord> &r_rec)
    {
        for (size_t i = 0; i < sort_cols_.size(); ++i)
        {
            auto &&lhs = l_rec->data + sort_cols_[i].offset;
            auto &&rhs = r_rec->data + sort_cols_[i].offset;

            int cmp_result = compare(lhs, rhs, sort_cols_[i].len, sort_cols_[i].type);

            if (cmp_result != 0)
            {
                return is_desc_[i] ? cmp_result > 0 : cmp_result < 0;
            }
        }
        return false; // 所有列都相等
    }

public:
    SortExecutor(std::unique_ptr<AbstractExecutor> prev, const std::vector<TabCol> &sel_cols, const std::vector<bool> &is_desc)
    {
        prev_ = std::move(prev);

        // 初始化多列排序信息
        sort_cols_.reserve(sel_cols.size());
        for (const auto &sel_col : sel_cols)
        {
            sort_cols_.emplace_back(*get_col(prev_->cols(), sel_col));
        }

        is_desc_ = is_desc;
        if (is_desc_.size() != sort_cols_.size())
        {
            is_desc_.resize(sort_cols_.size(), false); // 默认升序
        }

        tuple_num = 0;
        used_tuple.clear();
        len_ = prev_->tupleLen();
        current_index_ = 0;
        is_end_ = false;
    }

    // 保持向后兼容的单列排序构造函数
    SortExecutor(std::unique_ptr<AbstractExecutor> prev, const TabCol &sel_col, bool is_desc = false)
        : SortExecutor(std::move(prev), std::vector<TabCol>{sel_col}, std::vector<bool>{is_desc})
    {
    }

    void beginTuple() override
    {
        sorted_records_.clear();
        current_index_ = 0;
        is_end_ = false;
        current_tuple_ = nullptr;

        // 读取所有记录
        for (prev_->beginTuple(); !prev_->is_end(); prev_->nextTuple())
        {
            sorted_records_.emplace_back(prev_->Next());
        }

        // 空表
        if (sorted_records_.empty())
        {
            is_end_ = true;
            return;
        }

        // 排序所有记录
        std::sort(sorted_records_.begin(), sorted_records_.end(),
                  [this](const std::unique_ptr<RmRecord> &l_rec, const std::unique_ptr<RmRecord> &r_rec)
                  {
                      return compareRecords(l_rec, r_rec);
                  });

        // 设置第一个记录
        if (!sorted_records_.empty())
        {
            current_tuple_ = std::make_unique<RmRecord>(*sorted_records_[current_index_]);
        }
    }

    void nextTuple() override
    {
        ++current_index_;

        if (current_index_ < sorted_records_.size())
        {
            current_tuple_ = std::make_unique<RmRecord>(*sorted_records_[current_index_]);
        }
        else
        {
            is_end_ = true;
            current_tuple_ = nullptr;
        }
    }

    std::unique_ptr<RmRecord> Next() override
    {
        return std::make_unique<RmRecord>(*current_tuple_);
    }

    Rid &rid() override { return _abstract_rid; }

    bool is_end() const override { return is_end_; }

    const std::vector<ColMeta> &cols() const override { return prev_->cols(); }

    size_t tupleLen() const override { return prev_->tupleLen(); }

    std::string getType() { return "SortExecutor"; }
};
