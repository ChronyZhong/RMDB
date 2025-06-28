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
#include "index/ix_scan.h"
#include "system/sm.h"
#include <algorithm>

class IndexScanExecutor : public AbstractExecutor
{
private:
    std::string tab_name_;             // 表名称
    TabMeta tab_;                      // 表的元数据
    std::vector<Condition> conds_;     // 扫描条件
    RmFileHandle *fh_;                 // 表的数据文件句柄
    std::vector<ColMeta> cols_;        // 需要读取的字段
    size_t len_;                       // 选取出来的一条记录的长度
    std::vector<Condition> fed_conds_; // 扫描条件，和conds_字段相同

    std::vector<std::string> index_col_names_; // index scan涉及到的索引包含的字段
    IndexMeta index_meta_;                     // index scan涉及到的索引元数据

    Rid rid_;
    std::unique_ptr<RecScan> scan_;
    std::unique_ptr<RmRecord> rm_record_;

    SmManager *sm_manager_;
    bool gap_mode_;

public:
    IndexScanExecutor(SmManager *sm_manager, std::string tab_name, std::vector<Condition> conds,
                      std::vector<std::string> index_col_names,
                      Context *context, bool gap_mode = false) : tab_name_(std::move(tab_name)),
                                                                 conds_(std::move(conds)),
                                                                 index_col_names_(std::move(index_col_names)),
                                                                 sm_manager_(sm_manager),
                                                                 gap_mode_(gap_mode)
    {
        context_ = context;
        tab_ = sm_manager_->db_.get_table(tab_name_);
        index_meta_ = *(tab_.get_index_meta(index_col_names_));
        fh_ = sm_manager_->fhs_.at(tab_name_).get();
        cols_ = tab_.cols;
        len_ = cols_.back().offset + cols_.back().len;
        std::map<CompOp, CompOp> swap_op = {
            {OP_EQ, OP_EQ},
            {OP_NE, OP_NE},
            {OP_LT, OP_GT},
            {OP_GT, OP_LT},
            {OP_LE, OP_GE},
            {OP_GE, OP_LE},
        };

        for (auto &cond : conds_)
        {
            if (cond.lhs_col.tab_name != tab_name_)
            {
                // lhs is on other table, now rhs must be on this table
                assert(!cond.is_rhs_val && cond.rhs_col.tab_name == tab_name_);
                // swap lhs and rhs
                std::swap(cond.lhs_col, cond.rhs_col);
                cond.op = swap_op.at(cond.op);
            }
        }
        fed_conds_ = conds_;
    }

    void beginTuple() override
    {
        // 获取索引句柄
        std::string index_name = sm_manager_->get_ix_manager()->get_index_name(tab_name_, index_col_names_);
        auto ih = sm_manager_->ihs_.at(index_name).get();

        // 计算索引扫描范围
        Iid lower_iid = ih->leaf_begin();
        Iid upper_iid = ih->leaf_end();
        std::vector<Condition> remaining_conds;
        
        // 分离可以利用索引的条件和其他条件
        std::vector<Condition> index_conds;
        for (const auto &cond : fed_conds_)
        {
            if (canUseIndexForCondition(cond))
            {
                index_conds.push_back(cond);
            }
            else
            {
                remaining_conds.push_back(cond);
            }
        }

        // 如果有可利用索引的条件，计算具体范围
        std::vector<Condition> unused_index_conds;
        if (!index_conds.empty())
        {
            if (!calculateIndexRange(ih, index_conds, lower_iid, upper_iid, unused_index_conds))
            {
                // 计算范围失败，设为空扫描
                scan_ = nullptr;
                return;
            }
        }
        else
        {
            // 没有索引条件，所有条件都需要后续过滤
            remaining_conds = fed_conds_;
        }

        // 将无法利用索引的条件添加到剩余条件中
        remaining_conds.insert(remaining_conds.end(), unused_index_conds.begin(), unused_index_conds.end());

        // 更新剩余需要检查的条件
        fed_conds_ = remaining_conds;

        scan_ = std::make_unique<IxScan>(ih, lower_iid, upper_iid, sm_manager_->get_bpm());

        // 找到第一个满足剩余条件的记录
        while (!scan_->is_end())
        {
            rid_ = scan_->rid();
            rm_record_ = fh_->get_record(rid_, context_);
            if (fed_conds_.empty() || cmp_conds(rm_record_.get(), fed_conds_, cols_))
            {
                break;
            }
            scan_->next();
        }
    }

    void nextTuple() override
    {
        if (!scan_ || scan_->is_end())
        {
            return;
        }

        // 移动到下一个索引项
        scan_->next();

        // 找到下一个满足剩余条件的记录
        while (!scan_->is_end())
        {
            rid_ = scan_->rid();
            rm_record_ = fh_->get_record(rid_, context_);
            if (fed_conds_.empty() || cmp_conds(rm_record_.get(), fed_conds_, cols_))
            {
                break;
            }
            scan_->next();
        }
    }

    std::unique_ptr<RmRecord> Next() override
    {
        return std::move(rm_record_);
    }

    Rid &rid() override { return rid_; }

    bool is_end() const override
    {
        return !scan_ || scan_->is_end();
    }

    const std::vector<ColMeta> &cols() const override { return cols_; }

    size_t tupleLen() const override { return len_; }

    // 比较函数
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
    bool cmp_cond(const RmRecord *rec, const Condition &cond, const std::vector<ColMeta> &rec_cols)
    {
        const auto &lhs_col_meta = get_col(rec_cols, cond.lhs_col);
        const char *lhs_data = rec->data + lhs_col_meta->offset;
        char *rhs_data;
        ColType rhs_type;

        if (cond.is_rhs_val)
        {
            rhs_type = cond.rhs_val.type;
            rhs_data = cond.rhs_val.raw->data;
        }
        else
        {
            const auto &rhs_col_meta = get_col(rec_cols, cond.rhs_col);
            rhs_type = rhs_col_meta->type;
            rhs_data = rec->data + rhs_col_meta->offset;
        }

        if (lhs_col_meta->type != rhs_type)
        {
            throw IncompatibleTypeError(coltype2str(lhs_col_meta->type), coltype2str(rhs_type));
        }

        int cmp = compare(lhs_data, rhs_data, lhs_col_meta->len, rhs_type);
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

    bool cmp_conds(const RmRecord *rec, const std::vector<Condition> &conds, const std::vector<ColMeta> &rec_cols)
    {
        return std::all_of(conds.begin(), conds.end(), [&](const Condition &cond)
                           { return cmp_cond(rec, cond, rec_cols); });
    }

private:
    /**
     * @brief 检查条件是否可以利用当前索引（最左匹配原则）
     */
    bool canUseIndexForCondition(const Condition &cond) const
    {
        // 必须是右侧为值的条件
        if (!cond.is_rhs_val)
        {
            return false;
        }

        // 必须是当前表的列
        if (cond.lhs_col.tab_name != tab_name_)
        {
            return false;
        }

        // 检查是否是索引列
        auto it = std::find(index_col_names_.begin(), index_col_names_.end(), 
                           cond.lhs_col.col_name);
        if (it == index_col_names_.end())
        {
            return false;
        }

        // 支持等值和范围条件
        return cond.op == OP_EQ || cond.op == OP_LT || cond.op == OP_LE ||
               cond.op == OP_GT || cond.op == OP_GE;
    }

    /**
     * @brief 根据最左匹配原则计算索引扫描范围
     */
    bool calculateIndexRange(IxIndexHandle *ih, const std::vector<Condition> &conds,
                            Iid &lower_iid, Iid &upper_iid, std::vector<Condition> &unused_conds)
    {
        if (conds.empty())
        {
            return false;
        }
        
        // 按索引列顺序组织条件
        std::vector<std::vector<const Condition*>> col_conditions(index_col_names_.size());
        
        for (const auto &cond : conds)
        {
            auto it = std::find(index_col_names_.begin(), index_col_names_.end(), 
                               cond.lhs_col.col_name);
            if (it != index_col_names_.end())
            {
                size_t idx = std::distance(index_col_names_.begin(), it);
                col_conditions[idx].push_back(&cond);
            }
        }
        
        // 找到可以通过索引优化的有效列数
        // 最左匹配原则：一旦遇到范围条件，后续列就不能再利用索引
        int effective_cols = 0;
        bool found_range = false;
        
        for (size_t i = 0; i < col_conditions.size(); ++i)
        {
            if (col_conditions[i].empty())
            {
                break; // 最左匹配原则：缺少前置列
            }
            
            // 检查该列的条件类型
            bool has_eq = false;
            bool has_range = false;
            
            for (const auto* cond : col_conditions[i])
            {
                if (cond->op == OP_EQ)
                {
                    has_eq = true;
                }
                else
                {
                    has_range = true;
                }
            }
            
            if (found_range)
            {
                // 前面已经有范围条件，后续列不能再利用索引
                break;
            }
            
            if (has_eq && !has_range)
            {
                // 纯等值条件，可以继续
                effective_cols++;
            }
            else if (has_eq && has_range)
            {
                // 既有等值又有范围条件，使用等值，但这是最后一列
                effective_cols++;
                found_range = true;
            }
            else if (has_range)
            {
                // 纯范围条件，这是最后一个可以利用索引的列
                effective_cols++;
                found_range = true;
            }
        }
        
        if (effective_cols == 0)
        {
            // 没有任何条件可以利用索引，将所有条件放入unused_conds
            unused_conds = conds;
            return false;
        }
        
        // 将无法利用索引的条件添加到unused_conds中
        for (const auto &cond : conds)
        {
            auto it = std::find(index_col_names_.begin(), index_col_names_.end(), 
                               cond.lhs_col.col_name);
            if (it != index_col_names_.end())
            {
                size_t col_idx = std::distance(index_col_names_.begin(), it);
                if (col_idx >= effective_cols)
                {
                    // 该条件的列超出了有效范围，无法利用索引
                    unused_conds.push_back(cond);
                }
            }
        }
        
        char *lower_key = nullptr;
        char *upper_key = nullptr;
        
        try
        {
            lower_key = new char[index_meta_.col_tot_len];
            upper_key = new char[index_meta_.col_tot_len];
            memset(lower_key, 0, index_meta_.col_tot_len);
            memset(upper_key, 0xff, index_meta_.col_tot_len);
            
            bool has_lower_bound = false;
            bool has_upper_bound = false;
            bool has_range_in_last_col = false;
            
            // 逐列处理条件
            for (int col_idx = 0; col_idx < effective_cols; ++col_idx)
            {
                const auto& conditions = col_conditions[col_idx];
                
                // 检查该列是否有范围条件
                bool col_has_eq = false;
                bool col_has_range = false;
                
                for (const auto* cond : conditions)
                {
                    if (cond->op == OP_EQ)
                    {
                        col_has_eq = true;
                    }
                    else
                    {
                        col_has_range = true;
                    }
                }
                
                if (col_has_eq && !col_has_range)
                {
                    // 纯等值条件
                    const Condition* eq_cond = nullptr;
                    for (const auto* cond : conditions)
                    {
                        if (cond->op == OP_EQ)
                        {
                            eq_cond = cond;
                            break;
                        }
                    }
                    
                    if (eq_cond)
                    {
                        buildIndexKeyForColumn(eq_cond->rhs_val, lower_key, col_idx);
                        buildIndexKeyForColumn(eq_cond->rhs_val, upper_key, col_idx);
                    }
                }
                else if (col_has_range)
                {
                    // 有范围条件的列（这应该是最后一列）
                    has_range_in_last_col = true;
                    
                    // 优先处理等值条件
                    const Condition* eq_cond = nullptr;
                    for (const auto* cond : conditions)
                    {
                        if (cond->op == OP_EQ)
                        {
                            eq_cond = cond;
                            break;
                        }
                    }
                    
                    if (eq_cond)
                    {
                        // 有等值条件，使用等值
                        buildIndexKeyForColumn(eq_cond->rhs_val, lower_key, col_idx);
                        buildIndexKeyForColumn(eq_cond->rhs_val, upper_key, col_idx);
                    }
                    else
                    {
                        // 只有范围条件
                        const Condition* lower_cond = nullptr;  // > 或 >=
                        const Condition* upper_cond = nullptr;  // < 或 <=
                        
                        for (const auto* cond : conditions)
                        {
                            switch (cond->op)
                            {
                            case OP_GT:
                            case OP_GE:
                                if (!lower_cond || 
                                    (cond->op == OP_GT && lower_cond->op == OP_GE) ||
                                    (cond->op == lower_cond->op && compareValues(cond->rhs_val, lower_cond->rhs_val) > 0))
                                {
                                    lower_cond = cond;
                                }
                                break;
                            case OP_LT:
                            case OP_LE:
                                if (!upper_cond || 
                                    (cond->op == OP_LT && upper_cond->op == OP_LE) ||
                                    (cond->op == upper_cond->op && compareValues(cond->rhs_val, upper_cond->rhs_val) < 0))
                                {
                                    upper_cond = cond;
                                }
                                break;
                            }
                        }
                        
                        if (lower_cond)
                        {
                            buildIndexKeyForColumn(lower_cond->rhs_val, lower_key, col_idx);
                            has_lower_bound = true;
                        }
                        if (upper_cond)
                        {
                            buildIndexKeyForColumn(upper_cond->rhs_val, upper_key, col_idx);
                            has_upper_bound = true;
                        }
                    }
                }
            }
            
            // 计算索引位置
            if (has_range_in_last_col && (has_lower_bound || has_upper_bound))
            {
                // 最后一列有范围条件
                if (has_lower_bound && has_upper_bound)
                {
                    // 找到最后一列的范围条件
                    const auto& last_conditions = col_conditions[effective_cols - 1];
                    const Condition* lower_cond = nullptr;
                    const Condition* upper_cond = nullptr;
                    
                    for (const auto* cond : last_conditions)
                    {
                        if (cond->op == OP_GT || cond->op == OP_GE)
                        {
                            lower_cond = cond;
                        }
                        else if (cond->op == OP_LT || cond->op == OP_LE)
                        {
                            upper_cond = cond;
                        }
                    }
                    
                    lower_iid = (lower_cond && lower_cond->op == OP_GT) ? 
                               ih->upper_bound(lower_key) : ih->lower_bound(lower_key);
                    upper_iid = (upper_cond && upper_cond->op == OP_LT) ? 
                               ih->lower_bound(upper_key) : ih->upper_bound(upper_key);
                }
                else if (has_lower_bound)
                {
                    const auto& last_conditions = col_conditions[effective_cols - 1];
                    const Condition* lower_cond = nullptr;
                    for (const auto* cond : last_conditions)
                    {
                        if (cond->op == OP_GT || cond->op == OP_GE)
                        {
                            lower_cond = cond;
                            break;
                        }
                    }
                    
                    lower_iid = (lower_cond && lower_cond->op == OP_GT) ? 
                               ih->upper_bound(lower_key) : ih->lower_bound(lower_key);
                    upper_iid = ih->leaf_end();
                }
                else if (has_upper_bound)
                {
                    const auto& last_conditions = col_conditions[effective_cols - 1];
                    const Condition* upper_cond = nullptr;
                    for (const auto* cond : last_conditions)
                    {
                        if (cond->op == OP_LT || cond->op == OP_LE)
                        {
                            upper_cond = cond;
                            break;
                        }
                    }
                    
                    lower_iid = ih->leaf_begin();
                    upper_iid = (upper_cond && upper_cond->op == OP_LT) ? 
                               ih->lower_bound(upper_key) : ih->upper_bound(upper_key);
                }
            }
            else
            {
                // 全部是等值条件
                lower_iid = ih->lower_bound(lower_key);
                upper_iid = ih->upper_bound(lower_key);
            }
            
            delete[] lower_key;
            delete[] upper_key;
            
            return lower_iid != upper_iid;
        }
        catch (...)
        {
            delete[] lower_key;
            delete[] upper_key;
            return false;
        }
    }

    /**
     * @brief 根据值构建索引键
     */
    void buildIndexKey(const Value &val, char *key) const
    {
        // 获取索引第一列的元数据
        auto col_iter = std::find_if(tab_.cols.begin(), tab_.cols.end(), 
                                     [&](const ColMeta &col) { 
                                         return col.name == index_col_names_[0]; 
                                     });
        
        if (col_iter == tab_.cols.end()) {
            throw ColumnNotFoundError(index_col_names_[0]);
        }
        
        const ColMeta &index_col = *col_iter;
        
        // 检查类型匹配
        if (val.type != index_col.type) {
            throw IncompatibleTypeError(coltype2str(val.type), coltype2str(index_col.type));
        }
        
        // 根据列长度复制数据，确保不会越界
        size_t copy_len = std::min(static_cast<size_t>(val.raw->size), 
                                   static_cast<size_t>(index_col.len));
        memcpy(key, val.raw->data, copy_len);
        
        // 如果索引键长度大于值长度，用0填充剩余部分
        if (static_cast<size_t>(index_col.len) > copy_len) {
            memset(key + copy_len, 0, static_cast<size_t>(index_col.len) - copy_len);
        }
    }
    
    /**
     * @brief 为指定的索引列构建键值
     */
    void buildIndexKeyForColumn(const Value &val, char *key, size_t col_idx) const
    {
        if (col_idx >= index_col_names_.size()) {
            throw InternalError("Column index out of range");
        }
        
        // 获取指定列的元数据
        auto col_iter = std::find_if(tab_.cols.begin(), tab_.cols.end(), 
                                     [&](const ColMeta &col) { 
                                         return col.name == index_col_names_[col_idx]; 
                                     });
        
        if (col_iter == tab_.cols.end()) {
            throw ColumnNotFoundError(index_col_names_[col_idx]);
        }
        
        const ColMeta &index_col = *col_iter;
        
        // 检查类型匹配
        if (val.type != index_col.type) {
            throw IncompatibleTypeError(coltype2str(val.type), coltype2str(index_col.type));
        }
        
        // 计算在索引键中的偏移量
        size_t offset = 0;
        for (size_t i = 0; i < col_idx; ++i) {
            auto prev_col_iter = std::find_if(tab_.cols.begin(), tab_.cols.end(), 
                                              [&](const ColMeta &col) { 
                                                  return col.name == index_col_names_[i]; 
                                              });
            if (prev_col_iter != tab_.cols.end()) {
                offset += prev_col_iter->len;
            }
        }
        
        // 根据列长度复制数据到正确位置
        size_t copy_len = std::min(static_cast<size_t>(val.raw->size), 
                                   static_cast<size_t>(index_col.len));
        memcpy(key + offset, val.raw->data, copy_len);
        
        // 如果索引键长度大于值长度，用0填充剩余部分
        if (static_cast<size_t>(index_col.len) > copy_len) {
            memset(key + offset + copy_len, 0, static_cast<size_t>(index_col.len) - copy_len);
        }
    }
    
    /**
     * @brief 比较两个值的大小
     * @return <0 表示 val1 < val2, 0 表示相等, >0 表示 val1 > val2
     */
    int compareValues(const Value &val1, const Value &val2) const
    {
        if (val1.type != val2.type) {
            throw IncompatibleTypeError(coltype2str(val1.type), coltype2str(val2.type));
        }
        
        switch (val1.type)
        {
        case TYPE_INT:
        {
            int a = *reinterpret_cast<const int*>(val1.raw->data);
            int b = *reinterpret_cast<const int*>(val2.raw->data);
            return (a > b) - (a < b);
        }
        case TYPE_FLOAT:
        {
            float a = *reinterpret_cast<const float*>(val1.raw->data);
            float b = *reinterpret_cast<const float*>(val2.raw->data);
            return (a > b) - (a < b);
        }
        case TYPE_STRING:
        {
            int len = std::min(val1.raw->size, val2.raw->size);
            return memcmp(val1.raw->data, val2.raw->data, len);
        }
        default:
            throw InternalError("Unsupported data type for comparison");
        }
    }
};