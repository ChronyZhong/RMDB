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

class NestedLoopJoinExecutor : public AbstractExecutor {
   private:
    std::unique_ptr<AbstractExecutor> left_;    // 左儿子节点（需要join的表）
    std::unique_ptr<AbstractExecutor> right_;   // 右儿子节点（需要join的表）
    size_t len_;                                // join后获得的每条记录的长度
    std::vector<ColMeta> cols_;                 // join后获得的记录的字段

    std::vector<Condition> fed_conds_;          // join条件
    bool isend;
    
    std::unique_ptr<RmRecord> current_left_record_;   // 当前左表记录
    std::unique_ptr<RmRecord> joined_record_;         // 连接后的记录
    std::unique_ptr<RmRecord> current_right_record_;  // 当前右表记录，用于条件判断

   public:
    NestedLoopJoinExecutor(std::unique_ptr<AbstractExecutor> left, std::unique_ptr<AbstractExecutor> right, 
                            std::vector<Condition> conds) {
        left_ = std::move(left);
        right_ = std::move(right);
        len_ = left_->tupleLen() + right_->tupleLen();
        cols_ = left_->cols();
        auto right_cols = right_->cols();
        for (auto &col : right_cols) {
            col.offset += left_->tupleLen();
        }

        cols_.insert(cols_.end(), right_cols.begin(), right_cols.end());
        isend = false;
        fed_conds_ = std::move(conds);
    }

    void beginTuple() override {
        // 初始化左表扫描
        left_->beginTuple();
        if (left_->is_end()) {
            isend = true;
            return;
        }
        
        // 保存当前左表记录
        current_left_record_ = left_->Next();
        
        // 初始化右表扫描
        right_->beginTuple();
        
        // 如果右表为空或左表为空，直接结束
        if (right_->is_end() || left_->is_end()) {
            isend = true;
            return;
        }
        
        // 如果当前组合不满足连接条件，找下一个匹配
        if (!match_join_conds()) {
            nextTuple();
        }
    }

    void nextTuple() override {
        // 如果已结束，直接返回
        if (isend) {
            return;
        }
        
        // 移动到右表的下一条记录
        right_->nextTuple();
        
        // 如果右表到达末尾，移动左表到下一条记录并重置右表
        while (right_->is_end()) {
            left_->nextTuple();
            
            // 如果左表也到达末尾，连接结束
            if (left_->is_end()) {
                isend = true;
                return;
            }
            
            // 更新当前左表记录
            current_left_record_ = left_->Next();
            
            // 重置右表扫描
            right_->beginTuple();
            
            // 如果右表为空，连接结束
            if (right_->is_end()) {
                isend = true;
                return;
            }
        }
        
        // 持续寻找下一个匹配的记录组合
        while (!isend && !match_join_conds()) {
            right_->nextTuple();
            
            // 如果右表到达末尾，移动左表到下一条记录并重置右表
            while (right_->is_end()) {
                left_->nextTuple();
                
                // 如果左表也到达末尾，连接结束
                if (left_->is_end()) {
                    isend = true;
                    return;
                }
                
                // 更新当前左表记录
                current_left_record_ = left_->Next();
                
                // 重置右表扫描
                right_->beginTuple();
                
                // 如果右表为空，连接结束
                if (right_->is_end()) {
                    isend = true;
                    return;
                }
            }
        }
    }

    std::unique_ptr<RmRecord> Next() override {
        if (isend) {
            return nullptr;
        }
        
        // 使用已保存的右表记录，而不是重新获取
        // 合并左右表记录
        std::unique_ptr<RmRecord> joined_record = std::make_unique<RmRecord>(len_);
        
        // 复制左表数据
        memcpy(joined_record->data, current_left_record_->data, left_->tupleLen());
        
        // 复制右表数据
        memcpy(joined_record->data + left_->tupleLen(), current_right_record_->data, right_->tupleLen());
        
        return joined_record;
    }

    Rid &rid() override { return _abstract_rid; }
    
    // 判断是否到达结束位置
    bool is_end() const override {
        return isend;
    }
    
    // 返回记录长度
    size_t tupleLen() const override {
        return len_;
    }
    
    // 返回列元数据
    const std::vector<ColMeta> &cols() const override {
        return cols_;
    }
    
    // 返回执行器类型
    std::string getType() override {
        return "NestedLoopJoinExecutor";
    }
    
private:
    // 判断当前左右表记录是否满足连接条件
    bool match_join_conds() {
        if (fed_conds_.empty()) {
            return true;  // 无条件时，执行笛卡尔积
        }
        
        // 保存当前右表记录，避免消耗记录
        current_right_record_ = right_->Next();
        
        // 直接检查左右表记录是否满足连接条件
        return cmp_conds(current_left_record_.get(), current_right_record_.get(), fed_conds_, cols_);
    }
    
    // 判断是否满足单个谓词条件（直接处理左右表记录）
    bool cmp_cond(const RmRecord *lhs_rec, const RmRecord *rhs_rec, const Condition &cond, 
                  const std::vector<ColMeta> &rec_cols) {
        // 左边必然为列值
        const auto &lhs_col_meta = get_col(rec_cols, cond.lhs_col);
        const char *lhs_data;
        const char *rhs_data;
        ColType rhs_type;

        // 确定左值数据位置 - 根据列所属表决定从哪个记录中取数据
        if (lhs_col_meta->offset < left_->tupleLen()) {
            // 左表列
            lhs_data = lhs_rec->data + lhs_col_meta->offset;
        } else {
            // 右表列，需要从右表记录中获取，并调整偏移量
            lhs_data = rhs_rec->data + (lhs_col_meta->offset - left_->tupleLen());
        }

        // 提取右值的数据和类型
        if (cond.is_rhs_val) {
            // 常量值
            rhs_type = cond.rhs_val.type;
            rhs_data = cond.rhs_val.raw->data;
        } else {
            // 列值
            const auto &rhs_col_meta = get_col(rec_cols, cond.rhs_col);
            rhs_type = rhs_col_meta->type;
            
            // 根据右侧列所属表决定数据位置
            if (rhs_col_meta->offset < left_->tupleLen()) {
                // 左表列
                rhs_data = lhs_rec->data + rhs_col_meta->offset;
            } else {
                // 右表列
                rhs_data = rhs_rec->data + (rhs_col_meta->offset - left_->tupleLen());
            }
        }

        // 类型检查
        if (lhs_col_meta->type != rhs_type) {
            throw IncompatibleTypeError(coltype2str(lhs_col_meta->type), coltype2str(rhs_type));
        }

        // 使用ix_compare函数比较两个值
        int cmp = ix_compare(lhs_data, rhs_data, rhs_type, lhs_col_meta->len);
        
        switch (cond.op) {
            case OP_EQ: return cmp == 0;
            case OP_NE: return cmp != 0;
            case OP_LT: return cmp < 0;
            case OP_GT: return cmp > 0;
            case OP_LE: return cmp <= 0;
            case OP_GE: return cmp >= 0;
            default: throw InternalError("Unexpected op type!");
        }
    }

    // 判断记录是否满足所有条件
    bool cmp_conds(const RmRecord *lhs_rec, const RmRecord *rhs_rec, const std::vector<Condition> &conds,
                   const std::vector<ColMeta> &rec_cols) {
        return std::all_of(conds.begin(), conds.end(),
                          [&](const Condition &cond) { return cmp_cond(lhs_rec, rhs_rec, cond, rec_cols); });
    }
};