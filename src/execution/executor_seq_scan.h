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

class SeqScanExecutor : public AbstractExecutor {
   private:
    std::string tab_name_;              // 表的名称
    std::vector<Condition> conds_;      // scan的条件
    RmFileHandle *fh_;                  // 表的数据文件句柄
    std::vector<ColMeta> cols_;         // scan后生成的记录的字段
    size_t len_;                        // scan后生成的每条记录的长度
    std::vector<Condition> fed_conds_;  // 同conds_，两个字段相同

    Rid rid_;
    std::unique_ptr<RecScan> scan_;     // table_iterator

    SmManager *sm_manager_;

   public:
    SeqScanExecutor(SmManager *sm_manager, std::string tab_name, std::vector<Condition> conds, Context *context) {
        sm_manager_ = sm_manager;
        tab_name_ = std::move(tab_name);
        conds_ = std::move(conds);
        TabMeta &tab = sm_manager_->db_.get_table(tab_name_);
        fh_ = sm_manager_->fhs_.at(tab_name_).get();
        cols_ = tab.cols;
        len_ = cols_.back().offset + cols_.back().len;

        context_ = context;

        fed_conds_ = conds_;
    }

    void beginTuple() override {
        // 1. 创建该表的记录迭代器scan_
        scan_ = std::make_unique<RmScan>(fh_);
        
        // 2. 使用记录迭代器scan_扫描表中元组，直至遇到第一条满足选择条件的元组
        while (!scan_->is_end()) {
            rid_ = scan_->rid();  // 获取当前记录的RID
            auto rec = fh_->get_record(rid_, context_);  // 获取记录数据
            
            // 使用cmp_conds函数检查记录是否满足所有条件
            if (cmp_conds(rec.get(), fed_conds_, cols_)) {
                return;  // 找到第一条满足条件的记录
            }
            
            // 继续扫描下一条记录
            scan_->next();
        }
        // 如果没有找到符合条件的记录，scan_会停在末尾位置
    }

    void nextTuple() override {
        // 检查当前是否已经到达表的末尾
        if (scan_->is_end()) {
            return;
        }
        
        // 移动到下一条记录
        scan_->next();
        
        // 继续扫描表中元组，直至遇到下一条满足选择条件的元组
        while (!scan_->is_end()) {
            rid_ = scan_->rid();  // 获取当前记录的RID
            auto rec = fh_->get_record(rid_, context_);  // 获取记录数据
            
            // 使用cmp_conds函数检查记录是否满足所有条件
            if (cmp_conds(rec.get(), fed_conds_, cols_)) {
                return;  // 找到下一条满足条件的记录
            }
            
            // 继续扫描下一条记录
            scan_->next();
        }
        // 如果没有找到符合条件的记录，scan_会停在末尾位置
    }

    std::unique_ptr<RmRecord> Next() override {
        // 如果已经到达表的末尾，返回空
        if (scan_->is_end()) {
            return nullptr;
        }
        
        // 获取当前记录
        return fh_->get_record(rid_, context_);
    }

    Rid &rid() override { return rid_; }

    // 判断是否到达结束位置
    bool is_end() const override { 
        return scan_ == nullptr || scan_->is_end(); 
    }

    // 实现抽象方法：返回记录长度
    size_t tupleLen() const override { 
        return len_; 
    }

    // 实现抽象方法：返回列元数据
    const std::vector<ColMeta> &cols() const override { 
        return cols_; 
    }

    // 实现抽象方法：返回执行器类型
    std::string getType() override { 
        return "SeqScanExecutor"; 
    }

    // 判断是否满足单个谓词条件
    bool cmp_cond(const RmRecord *rec, const Condition &cond, const std::vector<ColMeta> &rec_cols) {
        const auto &lhs_col_meta = get_col(rec_cols, cond.lhs_col);
        const char *lhs_data = rec->data + lhs_col_meta->offset;
        char *rhs_data;
        ColType rhs_type;

        // 提取右值的数据和类型
        if (cond.is_rhs_val) {
            // 常量值
            rhs_type = cond.rhs_val.type;
            rhs_data = cond.rhs_val.raw->data;
        } else {
            // 列值
            const auto &rhs_col_meta = get_col(rec_cols, cond.rhs_col);
            rhs_type = rhs_col_meta->type;
            rhs_data = rec->data + rhs_col_meta->offset;
        }

        // 类型检查
        if (lhs_col_meta->type != rhs_type) {
            throw IncompatibleTypeError(coltype2str(lhs_col_meta->type), coltype2str(rhs_type));
        }

        // 直接使用ix_compare函数比较两个值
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
    bool cmp_conds(const RmRecord *rec, const std::vector<Condition> &conds, const std::vector<ColMeta> &rec_cols) {
        return std::all_of(conds.begin(), conds.end(), 
                          [&](const Condition &cond) { return cmp_cond(rec, cond, rec_cols); });
    }
};