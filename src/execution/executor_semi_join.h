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

/**
 * @brief SEMI JOIN执行器
 * 
 * SEMI JOIN返回左表中在右表中有匹配的记录。
 * 与INNER JOIN不同，SEMI JOIN不会重复左表记录，
 * 也不会返回右表的任何列。
 */
class SemiJoinExecutor : public AbstractExecutor
{
private:
    std::unique_ptr<AbstractExecutor> left_;  // 左儿子节点（需要返回的表）
    std::unique_ptr<AbstractExecutor> right_; // 右儿子节点（用于匹配的表）
    size_t len_;                              // 结果记录的长度（只包含左表）
    std::vector<ColMeta> cols_;               // 结果记录的字段（只包含左表）
    std::vector<Condition> fed_conds_;        // join条件
    std::unique_ptr<RmRecord> rm_record_;
    std::unique_ptr<RmRecord> lhs_rec_;
    bool is_right_empty_;

public:
    SemiJoinExecutor(std::unique_ptr<AbstractExecutor> left, std::unique_ptr<AbstractExecutor> right,
                     std::vector<Condition> conds) : left_(std::move(left)), right_(std::move(right)),
                                                     fed_conds_(std::move(conds))
    {
        // SEMI JOIN只返回左表的列
        len_ = left_->tupleLen();
        cols_ = left_->cols();
        is_right_empty_ = false;
    }

    std::string getType() override { return "SemiJoinExecutor"; }

    ColMeta get_col_offset(const TabCol &target) override
    {
        return left_->get_col_offset(target);
    }

    void beginTuple() override
    {
        left_->beginTuple();
        // 左表为空时直接返回
        if (left_->is_end())
        {
            return;
        }

        // 检查右表是否为空
        right_->beginTuple();
        if (right_->is_end())
        {
            is_right_empty_ = true;
            // 右表为空时，SEMI JOIN应该返回空结果
            // 将左表指针移到末尾，确保is_end()返回true
            while (!left_->is_end()) {
                left_->nextTuple();
            }
            return;
        }

        // 找到第一个有匹配的左表记录
        do
        {
            lhs_rec_ = left_->Next();
            if (hasMatchInRightTable())
            {
                // 创建结果记录（只包含左表数据）
                rm_record_ = std::make_unique<RmRecord>(len_);
                memcpy(rm_record_->data, lhs_rec_->data, len_);
                return;
            }
            left_->nextTuple();
        } while (!left_->is_end());
        
    }

    void nextTuple() override
    {
        if (left_->is_end())
        {
            return;
        }

        left_->nextTuple();
        
        // 寻找下一个有匹配的左表记录
        while (!left_->is_end())
        {
            lhs_rec_ = left_->Next();
            if (hasMatchInRightTable())
            {
                // 创建结果记录（只包含左表数据）
                rm_record_ = std::make_unique<RmRecord>(len_);
                memcpy(rm_record_->data, lhs_rec_->data, len_);
                return;
            }
            left_->nextTuple();
        }
        
    }

    std::unique_ptr<RmRecord> Next() override
    {
        return std::move(rm_record_);
    }

    Rid &rid() override { return _abstract_rid; }

    size_t tupleLen() const override { return len_; }

    const std::vector<ColMeta> &cols() const override { return cols_; }

    bool is_end() const override { return left_->is_end(); }

private:
    static inline int compare(const char *a, const char *b, int col_len, ColType col_type)
    {
        switch (col_type)
        {
        case TYPE_INT:
        {
            const int ai = *reinterpret_cast<const int *>(a);
            const int bi = *reinterpret_cast<const int *>(b);
            return (ai > bi) - (ai < bi);
        }
        case TYPE_FLOAT:
        {
            const float af = *reinterpret_cast<const float *>(a);
            const float bf = *reinterpret_cast<const float *>(b);
            return (af > bf) - (af < bf);
        }
        case TYPE_STRING:
            return memcmp(a, b, col_len);
        default:
            throw InternalError("Unexpected data type！");
        }
    }

    // 判断是否满足单个谓词条件
    bool cmp_cond(const RmRecord *lhs_rec, const RmRecord *rhs_rec, const Condition &cond,
                  const std::vector<ColMeta> &combined_cols)
    {
        // 左边必然为列值
        const auto &lhs_col_meta = get_col(combined_cols, cond.lhs_col);
        const char *lhs_data = lhs_rec->data + lhs_col_meta->offset;
        const char *rhs_data;
        ColType rhs_type;

        // 提取左值与右值的数据和类型
        // 常值
        if (cond.is_rhs_val)
        {
            rhs_type = cond.rhs_val.type;
            rhs_data = cond.rhs_val.raw->data;
        }
        else
        {
            // 列值
            const auto &rhs_col_meta = get_col(combined_cols, cond.rhs_col);
            rhs_type = rhs_col_meta->type;
            rhs_data = rhs_rec->data + rhs_col_meta->offset - left_->tupleLen(); // 记得减去左边的 tuplelen
        }

        if (lhs_col_meta->type != rhs_type)
        {
            throw IncompatibleTypeError(coltype2str(lhs_col_meta->type), coltype2str(rhs_type));
        }

        int cmp = compare(lhs_data, rhs_data, lhs_col_meta->len, lhs_col_meta->type);
        switch (cond.op)
        {
        case OP_EQ:
            return cmp == 0;
        case OP_NE:
            return cmp != 0;
        case OP_LT:
            return cmp < 0;
        case OP_GT:
            return cmp > 0;
        case OP_LE:
            return cmp <= 0;
        case OP_GE:
            return cmp >= 0;
        default:
            throw InternalError("Unexpected op type！");
        }
    }

    bool cmp_conds(const RmRecord *lhs_rec, const RmRecord *rhs_rec, const std::vector<Condition> &conds,
                   const std::vector<ColMeta> &combined_cols)
    {
        return std::all_of(conds.begin(), conds.end(), [&](const Condition &cond)
                           { return cmp_cond(lhs_rec, rhs_rec, cond, combined_cols); });
    }

    /**
     * @brief 检查左表当前记录是否在右表中有匹配
     * @return true 如果有匹配，false 否则
     */
    bool hasMatchInRightTable()
    {
        if (is_right_empty_)
        {
            return false;
        }

        // 创建合并的列元数据用于条件比较
        std::vector<ColMeta> combined_cols = left_->cols();
        auto right_cols = right_->cols();
        for (auto &col : right_cols)
        {
            col.offset += left_->tupleLen();
        }
        combined_cols.insert(combined_cols.end(), right_cols.begin(), right_cols.end());

        // 重新开始扫描右表
        right_->beginTuple();
        
        while (!right_->is_end())
        {
            auto rhs_rec = right_->Next();
            
            // 检查连接条件是否满足
            if (cmp_conds(lhs_rec_.get(), rhs_rec.get(), fed_conds_, combined_cols))
            {
                return true; // 找到匹配，立即返回
            }
            
            right_->nextTuple();
        }
        
        return false; // 没有找到匹配
    }
};
