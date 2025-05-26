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
#include "parser/ast.h"  

// 聚合状态，用于累积计算
struct AggregateState {
    int64_t count;
    double sum;
    Value max_val;
    Value min_val;
    bool initialized;
    
    AggregateState() : count(0), sum(0.0), initialized(false) {}
};

// 分组键，用于分组
class GroupKey {
private:
    std::string key_data_;
    
public:
    GroupKey(const std::vector<Value>& values) {
        // 将所有分组列的值序列化为字符串作为键
        for (const auto& val : values) {
            switch (val.type) {
                case TYPE_INT:
                    key_data_ += std::to_string(val.int_val) + "|";
                    break;
                case TYPE_FLOAT:
                    key_data_ += std::to_string(val.float_val) + "|";
                    break;
                case TYPE_STRING:
                    key_data_ += val.str_val + "|";
                    break;
                default:
                    key_data_ += "unknown|";
                    break;
            }
        }
    }
    
    bool operator==(const GroupKey& other) const {
        return key_data_ == other.key_data_;
    }
    
    const std::string& data() const { return key_data_; }
};

// 为GroupKey实现哈希函数
struct GroupKeyHash {
    std::size_t operator()(const GroupKey& key) const {
        return std::hash<std::string>{}(key.data());
    }
};

class AggregateExecutor : public AbstractExecutor {
private:
    std::unique_ptr<AbstractExecutor> prev_;
    std::vector<TabCol> group_by_cols_;  // 分组列
    std::vector<std::shared_ptr<ast::BoundExpr>> agg_exprs_;  // 聚合表达式
    std::vector<Condition> having_conds_;  // HAVING条件
    std::vector<ColMeta> cols_;  // 输出列元数据
    size_t len_;  // 输出记录长度
    
    // 预处理的列信息
    std::vector<ColMeta> sel_cols_;     // 选择列元数据
    std::vector<ColMeta> group_bys_;    // 分组列元数据
    std::vector<AggType> agg_types_;    // 聚合类型
    
    // 分组聚合结果
    std::unordered_map<GroupKey, std::vector<AggregateState>, GroupKeyHash> group_results_;
    std::unordered_map<GroupKey, std::vector<Value>, GroupKeyHash> group_keys_;
    
    // 迭代器
    decltype(group_results_)::iterator current_group_;
    bool is_computed_;
    bool is_end_;
    
public:
    AggregateExecutor(std::unique_ptr<AbstractExecutor> prev,
                     const std::vector<TabCol>& group_by_cols,
                     const std::vector<std::shared_ptr<ast::BoundExpr>>& agg_exprs,
                     const std::vector<Condition>& having_conds = {})
        : prev_(std::move(prev)), group_by_cols_(group_by_cols), 
          agg_exprs_(agg_exprs), having_conds_(having_conds),
          is_computed_(false), is_end_(false) {
        
        // 获取输入列元数据
        auto input_cols = prev_->cols();
        
        // 预处理分组列信息
        for (const auto& group_col : group_by_cols_) {
            group_bys_.emplace_back(*get_col(input_cols, group_col));
        }
        
        // 预处理聚合表达式信息
        len_ = 0;
        for (const auto& agg_expr : agg_exprs_) {
            agg_types_.push_back(agg_expr->type);
            
            ColMeta agg_col;
            agg_col.name = agg_expr->alias.empty() ? 
                (agg_expr->type == AggType::AGG_COUNT ? "COUNT(*)" : 
                 (agg_expr->col ? agg_expr->col->col_name : "UNKNOWN")) : 
                agg_expr->alias;
            agg_col.tab_name = "";
            agg_col.offset = len_;
            
            // 根据聚合函数类型设置列类型和长度
            switch (agg_expr->type) {
                case AggType::AGG_COUNT:
                    agg_col.type = TYPE_INT;
                    agg_col.len = sizeof(int);
                    break;
                case AggType::AGG_SUM:
                case AggType::AGG_AVG:
                    agg_col.type = TYPE_FLOAT;
                    agg_col.len = sizeof(double);
                    break;
                case AggType::AGG_MAX:
                case AggType::AGG_MIN:
                    if (agg_expr->col) {
                        TabCol target_col = {agg_expr->col->tab_name, agg_expr->col->col_name};
                        auto orig_col = *get_col(input_cols, target_col);
                        agg_col.type = orig_col.type;
                        agg_col.len = orig_col.len;
                    } else {
                        agg_col.type = TYPE_INT;
                        agg_col.len = sizeof(int);
                    }
                    break;
                case AggType::AGG_COL:
                    // 普通列，不是聚合函数
                    if (agg_expr->col) {
                        TabCol target_col = {agg_expr->col->tab_name, agg_expr->col->col_name};
                        auto orig_col = *get_col(input_cols, target_col);
                        agg_col.type = orig_col.type;
                        agg_col.len = orig_col.len;
                    } else {
                        // 默认设置
                        agg_col.type = TYPE_INT;
                        agg_col.len = sizeof(int);
                    }
                    break;
            }
            
            sel_cols_.push_back(agg_col);
            len_ += agg_col.len;
        }
        
        // 构建最终输出列 (分组列 + 聚合列)
        size_t offset = 0;
        
        // 添加分组列
        for (const auto& group_col : group_bys_) {
            ColMeta output_col = group_col;
            output_col.offset = offset;
            cols_.push_back(output_col);
            offset += output_col.len;
        }
        
        // 添加聚合列
        for (const auto& sel_col : sel_cols_) {
            ColMeta output_col = sel_col;
            output_col.offset = offset;
            cols_.push_back(output_col);
            offset += output_col.len;
        }
        
        len_ = offset;
    }
    
    void beginTuple() override {
        if (!is_computed_) {
            computeAggregates();
            is_computed_ = true;
        }
        current_group_ = group_results_.begin();
        is_end_ = (current_group_ == group_results_.end());
    }
    
    void nextTuple() override {
        if (current_group_ != group_results_.end()) {
            ++current_group_;
        }
        is_end_ = (current_group_ == group_results_.end());
    }
    
private:
    void computeAggregates() {
        prev_->beginTuple();
        
        // 如果没有分组列，创建一个空的分组键表示全局聚合
        if (group_by_cols_.empty()) {
            std::vector<Value> empty_group;
            GroupKey empty_key(empty_group);
            group_results_[empty_key].resize(agg_exprs_.size());
            group_keys_[empty_key] = empty_group;
        }
        
        while (!prev_->is_end()) {
            auto record = prev_->Next();
            if (!record) {
                prev_->nextTuple();
                continue;
            }
            
            // 提取分组键
            std::vector<Value> group_values;
            for (const auto& group_col : group_bys_) {
                Value val = extractValueFromRecord(record.get(), group_col);
                group_values.push_back(val);
            }
            
            GroupKey group_key(group_values);
            
            // 初始化该组的聚合状态
            if (group_results_.find(group_key) == group_results_.end()) {
                group_results_[group_key].resize(agg_exprs_.size());
                group_keys_[group_key] = group_values;
            }
            
            // 更新聚合状态
            auto& agg_states = group_results_[group_key];
            for (size_t i = 0; i < agg_exprs_.size(); ++i) {
                updateAggregateState(agg_states[i], agg_exprs_[i], record.get());
            }
            
            prev_->nextTuple();
        }
        
        // 应用HAVING条件过滤
        applyHavingConditions();
        
        // 修复空结果集问题
        if (group_results_.empty() && !agg_exprs_.empty()) {
            bool has_aggregate = false;
            for (const auto& expr : agg_exprs_) {
                if (expr->is_aggregate()) {
                    has_aggregate = true;
                    break;
                }
            }
            
            if (has_aggregate && group_by_cols_.empty()) {
                std::vector<Value> empty_group;
                GroupKey empty_key(empty_group);
                group_results_[empty_key].resize(agg_exprs_.size());
                group_keys_[empty_key] = empty_group;
                
                auto& states = group_results_[empty_key];
                for (size_t i = 0; i < agg_exprs_.size(); ++i) {
                    const auto& expr = agg_exprs_[i];
                    if (expr->type == AggType::AGG_COUNT) {
                        states[i].count = 0;
                    }
                }
            }
        }
    }
    
    void updateAggregateState(AggregateState& state, const std::shared_ptr<ast::BoundExpr>& expr, RmRecord* record) {
        if (expr->type == AggType::AGG_COUNT) {
            if (!expr->col) {
                // COUNT(*) 
                state.count++;
            } else {
                // COUNT(column) - 需要检查NULL值
                TabCol target_col = {expr->col->tab_name, expr->col->col_name};
                auto input_cols = prev_->cols();
                auto col_meta = *get_col(input_cols, target_col);
                Value val = extractValueFromRecord(record, col_meta);
                
                // 改进NULL值检查
                bool is_null = false;
                if (col_meta.type == TYPE_STRING) {
                    is_null = val.str_val.empty() || val.str_val.find_first_not_of('\0') == std::string::npos;
                }
                
                if (!is_null) {
                    state.count++;
                }
            }
            return;
        }
        
        if (expr->type == AggType::AGG_COL) {
            // 非聚合列，不需要更新状态
            return;
        }
        
        // 对于其他聚合函数，需要实际的列值
        if (!expr->col) {
            return;
        }
        
        TabCol target_col = {expr->col->tab_name, expr->col->col_name};
        auto input_cols = prev_->cols();
        auto col_meta = *get_col(input_cols, target_col);
        Value val = extractValueFromRecord(record, col_meta);
        
        // 改进NULL值检查
        bool is_null = false;
        if (col_meta.type == TYPE_STRING) {
            is_null = val.str_val.empty() || val.str_val.find_first_not_of('\0') == std::string::npos;
        }
        
        if (is_null) {
            return;  // 跳过NULL值
        }
        
        switch (expr->type) {
            case AggType::AGG_SUM:
            case AggType::AGG_AVG:
                if (col_meta.type == TYPE_INT) {
                    state.sum += val.int_val;
                    state.count++;
                } else if (col_meta.type == TYPE_FLOAT) {
                    state.sum += val.float_val;
                    state.count++;
                } else {
                    throw InternalError("SUM/AVG can only be applied to numeric columns");
                }
                break;
            case AggType::AGG_MAX:
                if (!state.initialized || compareValues(val, state.max_val) > 0) {
                    state.max_val = val;
                    state.max_val.type = val.type;
                    state.initialized = true;
                }
                break;
            case AggType::AGG_MIN:
                if (!state.initialized || compareValues(val, state.min_val) < 0) {
                    state.min_val = val;
                    state.min_val.type = val.type;
                    state.initialized = true;
                }
                break;
            default:
                break;
        }
    }
    
    Value extractValueFromRecord(RmRecord* record, const ColMeta& col_meta) {
        Value val;
        char* data = record->data + col_meta.offset;
        
        switch (col_meta.type) {
            case TYPE_INT:
                val.type = TYPE_INT;
                val.int_val = *reinterpret_cast<int*>(data);
                break;
            case TYPE_FLOAT:
                val.type = TYPE_FLOAT;
                val.float_val = *reinterpret_cast<double*>(data);
                break;
            case TYPE_STRING:
                val.type = TYPE_STRING;
                val.str_val = std::string(data, col_meta.len);
                // 移除字符串末尾的空字符
                val.str_val = val.str_val.c_str();
                break;
            default:
                throw InternalError("Unsupported column type in aggregate");
        }
        
        return val;
    }
    
    void writeValueToRecord(RmRecord* record, size_t offset, const Value& val, ColType type, int len) {
        char* data = record->data + offset;
        
        switch (type) {
            case TYPE_INT:
                *reinterpret_cast<int*>(data) = val.int_val;
                break;
            case TYPE_FLOAT:
                *reinterpret_cast<double*>(data) = val.float_val;
                break;
            case TYPE_STRING:
                memset(data, 0, len);
                memcpy(data, val.str_val.c_str(), std::min(len, static_cast<int>(val.str_val.length())));
                break;
            default:
                throw InternalError("Unsupported column type in aggregate output");
        }
    }
    
    int compareValues(const Value& a, const Value& b) {
        if (a.type != b.type) {
            std::string type_a, type_b;
            switch (a.type) {
                case TYPE_INT: type_a = "INT"; break;
                case TYPE_FLOAT: type_a = "FLOAT"; break;
                case TYPE_STRING: type_a = "STRING"; break;
                default: type_a = "UNKNOWN"; break;
            }
            switch (b.type) {
                case TYPE_INT: type_b = "INT"; break;
                case TYPE_FLOAT: type_b = "FLOAT"; break;
                case TYPE_STRING: type_b = "STRING"; break;
                default: type_b = "UNKNOWN"; break;
            }
            throw IncompatibleTypeError(type_a, type_b);
        }
        
        switch (a.type) {
            case TYPE_INT:
                return (a.int_val > b.int_val) - (a.int_val < b.int_val);
            case TYPE_FLOAT:
                return (a.float_val > b.float_val) - (a.float_val < b.float_val);
            case TYPE_STRING:
                return a.str_val.compare(b.str_val);
            default:
                throw InternalError("Unsupported type for comparison");
        }
    }
    
    void applyHavingConditions() {
        if (having_conds_.empty()) {
            return;
        }
        
        // HAVING条件过滤实现
        auto it = group_results_.begin();
        while (it != group_results_.end()) {
            // 构建当前组的记录用于条件检查
            auto temp_record = buildGroupRecord(it);
            
            // 使用与其他执行器相同的条件检查方式
            bool satisfies_having = cmp_conds(temp_record.get(), having_conds_, cols_);
            
            if (satisfies_having) {
                ++it;
            } else {
                group_keys_.erase(it->first);
                it = group_results_.erase(it);
            }
        }
    }
    
    // 构建分组记录的辅助方法
    std::unique_ptr<RmRecord> buildGroupRecord(const decltype(group_results_)::iterator& group_it) {
        auto temp_record = std::make_unique<RmRecord>(len_);
        size_t offset = 0;
        
        // 填充分组列数据
        const auto& group_key_values = group_keys_[group_it->first];
        for (size_t i = 0; i < group_bys_.size(); ++i) {
            const auto& col = cols_[i];
            const auto& value = group_key_values[i];
            writeValueToRecord(temp_record.get(), offset, value, col.type, col.len);
            offset += col.len;
        }
        
        // 填充聚合结果数据
        const auto& agg_states = group_it->second;
        for (size_t i = 0; i < agg_exprs_.size(); ++i) {
            const auto& agg_expr = agg_exprs_[i];
            const auto& agg_state = agg_states[i];
            const auto& col = cols_[group_bys_.size() + i];
            
            Value result_val = computeAggregateValue(agg_expr, agg_state, col, group_key_values);
            writeValueToRecord(temp_record.get(), offset, result_val, col.type, col.len);
            offset += col.len;
        }
        
        return temp_record;
    }
    
    // 计算聚合值的辅助方法
    Value computeAggregateValue(const std::shared_ptr<ast::BoundExpr>& agg_expr, 
                               const AggregateState& agg_state, 
                               const ColMeta& col,
                               const std::vector<Value>& group_key_values) {
        Value result_val;
        
        switch (agg_expr->type) {
            case AggType::AGG_COUNT:
                result_val.type = TYPE_INT;
                result_val.int_val = static_cast<int>(agg_state.count);
                break;
            case AggType::AGG_SUM:
                result_val.type = TYPE_FLOAT;
                result_val.float_val = agg_state.sum;
                break;
            case AggType::AGG_AVG:
                result_val.type = TYPE_FLOAT;
                result_val.float_val = agg_state.count > 0 ? agg_state.sum / agg_state.count : 0.0;
                break;
            case AggType::AGG_MAX:
                if (agg_state.initialized) {
                    result_val = agg_state.max_val;
                } else {
                    result_val.type = col.type;
                    setDefaultValue(result_val, col.type);
                }
                break;
            case AggType::AGG_MIN:
                if (agg_state.initialized) {
                    result_val = agg_state.min_val;
                } else {
                    result_val.type = col.type;
                    setDefaultValue(result_val, col.type);
                }
                break;
            case AggType::AGG_COL:
                // 普通列从分组键中获取
                if (agg_expr->col) {
                    TabCol target = {agg_expr->col->tab_name, agg_expr->col->col_name};
                    for (size_t j = 0; j < group_by_cols_.size(); ++j) {
                        if (group_by_cols_[j].tab_name == target.tab_name && 
                            group_by_cols_[j].col_name == target.col_name) {
                            result_val = group_key_values[j];
                            break;
                        }
                    }
                }
                break;
        }
        
        return result_val;
    }
    
    // 设置默认值的辅助方法
    void setDefaultValue(Value& val, ColType type) {
        switch (type) {
            case TYPE_INT:
                val.int_val = 0;
                break;
            case TYPE_FLOAT:
                val.float_val = 0.0;
                break;
            case TYPE_STRING:
                val.str_val = "";
                break;
        }
    }
    
    std::unique_ptr<RmRecord> Next() override {
        if (is_end_) {
            return nullptr;
        }
        
        // 使用辅助方法构建记录
        return buildGroupRecord(current_group_);
    }
    
    bool is_end() const override {
        return is_end_;
    }
    
    Rid& rid() override { return _abstract_rid; }
    
    const std::vector<ColMeta>& cols() const override {
        return cols_;
    }
    
    size_t tupleLen() const override {
        return len_;
    }
    
    std::string getType() override {
        return "AggregateExecutor";
    }

    // 添加缺失的HAVING条件比较方法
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
