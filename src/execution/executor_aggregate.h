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

// 聚合值，用于累积计算
struct AggregateValue
{
    // 用 rmcord 可能更好，select 里面的聚合值
    std::vector<Value> values;
    // having 里面的聚合值
    std::vector<Value> having_values;
};

//
struct AggregateKey
{
    // 用 rmcord 可能更好
    std::vector<Value> group_bys;
};

struct AggregateKeyHash
{
    std::size_t operator()(const AggregateKey &key) const
    {
        std::size_t hash = 0;
        for (const auto &value : key.group_bys)
        {
            switch (value.type)
            {
            case TYPE_INT:
            {
                hash ^= std::hash<int>()(value.int_val);
                break;
            }
            case TYPE_FLOAT:
            {
                hash ^= std::hash<float>()(value.float_val);
                break;
            }
            case TYPE_STRING:
            {
                hash ^= std::hash<std::string>()(value.str_val);
                break;
            }
            }
            // hash ^= std::hash<int>()(value.int_val) ^ std::hash<float>()(value.float_val) ^ std::hash<std::string>()(
            //     value.str_val);
        }
        return hash;
    }
};

struct AggregateKeyEqual
{
    bool operator()(const AggregateKey &lhs, const AggregateKey &rhs) const
    {
        return lhs.group_bys == rhs.group_bys;
    }
};

class AggregateExecutor : public AbstractExecutor {
private:
    std::unique_ptr<AbstractExecutor> prev_;
    std::vector<ColMeta> sel_cols_;                   // 选择的聚合列元数据
    std::vector<AggType> agg_types_;                  // 聚合函数类型
    std::vector<ColMeta> group_bys_;                  // 分组列元数据
    std::vector<Condition> having_conds_;             // HAVING条件
    std::vector<ColMeta> having_cols_;

    // 结果存储
    std::unordered_map<AggregateKey, AggregateValue, AggregateKeyHash, AggregateKeyEqual> agg_result_;
    std::vector<std::pair<AggregateKey, AggregateValue>> result_tuples_;
    size_t current_index_;
    bool computed_;
    
    // 元数据
    std::vector<ColMeta> cols_; // scan后生成的记录的字段
    size_t len_; // scan后生成的每条记录的长度

    bool has_group_col_{false};

public:
    AggregateExecutor(std::unique_ptr<AbstractExecutor> prev,
                      const std::vector<TabCol> &sel_cols,
                      const std::vector<AggType> &agg_types,
                      const std::vector<TabCol> &group_bys,
                      std::vector<Condition> having_conds,
                      Context *context)
        : prev_(std::move(prev)), agg_types_(agg_types),
          having_conds_(having_conds), current_index_(0), computed_(false)
    {
        // 将前一个执行器结点获取到的列的元数据转移到cols_中
        cols_ = prev_->cols();
        // 通过cols_构建sel_cols_
        len_ = 0;
        for (std::size_t i = 0; i < sel_cols.size(); ++i)
        {
            auto &sel_col = sel_cols[i];
            has_group_col_ |= agg_types_[i] == AGG_COL;
            // count(*)
            if (agg_types_[i] == AGG_COUNT && sel_col.tab_name.empty() && sel_col.col_name.empty())
            {
                sel_cols_.emplace_back();
                sel_cols_.back().type = TYPE_INT;
                sel_cols_.back().len = sizeof(int);
                sel_cols_.back().offset = sizeof(int);
            }
            else
            {
                sel_cols_.emplace_back(*get_col(cols_, sel_col));
                if (agg_types_[i] == AGG_COUNT && sel_cols_.back().type != TYPE_INT)
                {
                    sel_cols_.back().type = TYPE_INT;
                    sel_cols_.back().len = sizeof(int);
                    sel_cols_.back().offset = sizeof(int);
                }
            }
            len_ += sel_cols_.back().len;
        }
        // 通过cols_构建having_cols_
        for (auto &having_cond : having_conds_)
        {
            // count(*)
            if (having_cond.agg_type == AGG_COUNT && having_cond.lhs_col.tab_name.empty() && having_cond.lhs_col.col_name.empty())
            {
                having_cols_.emplace_back();
                having_cols_.back().type = TYPE_INT;
                having_cols_.back().len = sizeof(int);
                having_cols_.back().offset = sizeof(int);
            }
            else
            {
                having_cols_.emplace_back(*get_col(cols_, having_cond.lhs_col));
                if (having_cond.agg_type == AGG_COUNT && having_cols_.back().type != TYPE_INT)
                {
                    having_cols_.back().type = TYPE_INT;
                    having_cols_.back().len = sizeof(int);
                    having_cols_.back().offset = sizeof(int);
                }
            }
        }

        // 通过cols_构建group_bys_
        for (auto &group_by : group_bys)
        {
            group_bys_.emplace_back(*get_col(cols_, group_by));
        }

        context_ = context;
    }

    void beginTuple() override {
        if (!computed_) {
            computeAggregates();
            computed_ = true;
        }
        current_index_ = 0;
    }

    void nextTuple() override {
        current_index_++;
    }

    std::unique_ptr<RmRecord> Next() override {
        if (is_end()) {
            return nullptr;
        }
        
        const auto& [key, value] = result_tuples_[current_index_];
        
        // 创建结果记录
        auto result = std::make_unique<RmRecord>(len_);
        size_t offset = 0;
        
        // 首先写入GROUP BY列的值
        for (size_t i = 0; i < group_bys_.size(); ++i) {
            const auto& group_val = key.group_bys[i];
            memcpy(result->data + offset, group_val.raw->data, group_val.raw->size);
            offset += group_val.raw->size;
        }
        
        // 然后写入聚合结果
        for (size_t i = 0; i < value.values.size(); ++i) {
            const auto& agg_val = value.values[i];
            memcpy(result->data + offset, agg_val.raw->data, agg_val.raw->size);
            offset += agg_val.raw->size;
        }
        
        return result;
    }

    Rid& rid() override { return _abstract_rid; }
    
    bool is_end() const override {
        return current_index_ >= result_tuples_.size();
    }

    const std::vector<ColMeta> &cols() const override { return sel_cols_; }

    size_t tupleLen() const override { 
        return len_; 
    }
    
    std::string getType() override { 
        return "AggregateExecutor"; 
    }

private:
    // 生成初始聚合值
    AggregateValue generateInitialAggregateValue() {
        AggregateValue agg_val;
        agg_val.values.resize(agg_types_.size());
        agg_val.having_values.resize(agg_types_.size());
        
        for (size_t i = 0; i < agg_types_.size(); ++i) {
            Value& val = agg_val.values[i];
            Value& having_val = agg_val.having_values[i];
            
            switch (agg_types_[i]) {
                case AGG_COUNT:
                    val.type = TYPE_INT;
                    val.int_val = 0;
                    val.init_raw(sizeof(int));
                    having_val = val;
                    break;
                case AGG_SUM:
                    if (sel_cols_[i].name.empty()) {
                        // COUNT(*)
                        val.type = TYPE_INT;
                        val.int_val = 0;
                        val.init_raw(sizeof(int));
                    } else {
                        val.type = sel_cols_[i].type;
                        if (sel_cols_[i].type == TYPE_INT) {
                            val.int_val = 0;
                            val.init_raw(sizeof(int));
                        } else if (sel_cols_[i].type == TYPE_FLOAT) {
                            val.float_val = 0.0f;
                            val.init_raw(sizeof(float));
                        }
                    }
                    having_val = val;
                    break;
                case AGG_AVG:
                    val.type = TYPE_FLOAT;
                    val.float_val = 0.0f;
                    val.init_raw(sizeof(float));
                    having_val.type = TYPE_INT;
                    having_val.int_val = 0;  // count
                    having_val.init_raw(sizeof(int));
                    break;
                case AGG_MIN:
                case AGG_MAX:
                    val.type = sel_cols_[i].type;
                    having_val.type = TYPE_INT;
                    having_val.int_val = 0;  // 0表示未初始化
                    having_val.init_raw(sizeof(int));
                    
                    if (sel_cols_[i].type == TYPE_INT) {
                        val.init_raw(sizeof(int));
                    } else if (sel_cols_[i].type == TYPE_FLOAT) {
                        val.init_raw(sizeof(float));
                    } else if (sel_cols_[i].type == TYPE_STRING) {
                        val.init_raw(sel_cols_[i].len);
                    }
                    break;
                case AGG_COL:
                    break;
            }
        }
        
        return agg_val;
    }

    void computeAggregates() {
        agg_result_.clear();
        result_tuples_.clear();
        
        // 遍历所有输入记录
        prev_->beginTuple();
        while (!prev_->is_end()) {
            auto record = prev_->Next();
            if (!record) {
                prev_->nextTuple();
                continue;
            }
            
            // 创建分组键并更新聚合值
            AggregateKey group_key;
            group_key.group_bys.reserve(group_bys_.size());
            
            // 提取分组键值
            for (const auto& group_col : group_bys_) {
                Value val = extractColumnValue(record.get(), group_col);
                group_key.group_bys.push_back(val);
            }
            
            // 获取或创建聚合值
            auto& agg_val = agg_result_[group_key];
            if (agg_val.values.empty()) {
                // 初始化
                agg_val = generateInitialAggregateValue();
            }
            
            // 更新聚合值
            for (size_t i = 0; i < agg_types_.size(); ++i) {
                Value& val = agg_val.values[i];
                Value& having_val = agg_val.having_values[i];
                
                switch (agg_types_[i]) {
                    case AGG_COUNT:
                        val.int_val++;
                        having_val.int_val = val.int_val;
                        break;
                        
                    case AGG_SUM: {
                        if (sel_cols_[i].name.empty()) {
                            // COUNT(*)
                            val.int_val++;
                            having_val.int_val = val.int_val;
                        } else {
                            Value col_val = extractColumnValue(record.get(), sel_cols_[i]);
                            if (val.type == TYPE_INT) {
                                val.int_val += col_val.int_val;
                            } else if (val.type == TYPE_FLOAT) {
                                val.float_val += col_val.float_val;
                            }
                            having_val = val;
                        }
                        break;
                    }
                    
                    case AGG_AVG: {
                        Value col_val = extractColumnValue(record.get(), sel_cols_[i]);
                        having_val.int_val++;  // count
                        if (col_val.type == TYPE_INT) {
                            val.float_val += col_val.int_val;
                        } else if (col_val.type == TYPE_FLOAT) {
                            val.float_val += col_val.float_val;
                        }
                        break;
                    }

                    case AGG_MIN:
                    {
                        Value col_val = extractColumnValue(record.get(), sel_cols_[i]);
                        if (having_val.int_val == 0)
                        { // 第一次
                            // 手动复制值，保持val.raw不变
                            val.type = col_val.type;
                            val.int_val = col_val.int_val;
                            val.float_val = col_val.float_val;
                            val.str_val = col_val.str_val;
                            having_val.int_val = 1;
                        }
                        else
                        {
                            if (compareValues(col_val, val) < 0)
                            {
                                // 手动复制值，保持val.raw不变
                                val.type = col_val.type;
                                val.int_val = col_val.int_val;
                                val.float_val = col_val.float_val;
                                val.str_val = col_val.str_val;
                            }
                        }
                        break;
                    }

                    case AGG_MAX:
                    {
                        Value col_val = extractColumnValue(record.get(), sel_cols_[i]);
                        if (having_val.int_val == 0)
                        { // 第一次
                            // 手动复制值，保持val.raw不变
                            val.type = col_val.type;
                            val.int_val = col_val.int_val;
                            val.float_val = col_val.float_val;
                            val.str_val = col_val.str_val;
                            having_val.int_val = 1;
                        }
                        else
                        {
                            if (compareValues(col_val, val) > 0)
                            {
                                // 手动复制值，保持val.raw不变
                                val.type = col_val.type;
                                val.int_val = col_val.int_val;
                                val.float_val = col_val.float_val;
                                val.str_val = col_val.str_val;
                            }
                        }
                        break;
                    }

                    case AGG_COL:
                    {
                        // 直接复制列值，不进行聚合计算
                        Value col_val = extractColumnValue(record.get(), sel_cols_[i]);
                        // 手动复制值，保持val.raw不变
                        val.type = col_val.type;
                        val.int_val = col_val.int_val;
                        val.float_val = col_val.float_val;
                        val.str_val = col_val.str_val;
                        // 同样处理having_val
                        having_val.type = col_val.type;
                        having_val.int_val = col_val.int_val;
                        having_val.float_val = col_val.float_val;
                        having_val.str_val = col_val.str_val;
                        break;
                    }
                }
            }
            // 这行没有执行吗？直接就跳过去了？
            prev_->nextTuple();
        }
        
        // 如果没有任何记录且没有GROUP BY，需要返回一行默认结果
        if (agg_result_.empty() && group_bys_.empty()) {
            AggregateKey empty_key;
            agg_result_[empty_key] = generateInitialAggregateValue();
        }
        
        // 完成聚合计算并应用HAVING条件
        for (auto& [key, value] : agg_result_) {
            // 处理最终聚合结果
            for (size_t i = 0; i < agg_types_.size(); ++i) {
                Value& val = value.values[i];
                const Value& having_val = value.having_values[i];
                
                // 处理AVG聚合的最终计算
                if (agg_types_[i] == AGG_AVG && having_val.int_val > 0) {
                    val.float_val /= having_val.int_val;
                }
                
                // 更新raw数据
                switch (val.type) {
                    case TYPE_INT:
                        memcpy(val.raw->data, &val.int_val, sizeof(int));
                        break;
                    case TYPE_FLOAT:
                        memcpy(val.raw->data, &val.float_val, sizeof(float));
                        break;
                    case TYPE_STRING: {
                        size_t copy_len = std::min(val.str_val.length(), static_cast<size_t>(val.raw->size));
                        memcpy(val.raw->data, val.str_val.c_str(), copy_len);
                        if (copy_len < static_cast<size_t>(val.raw->size)) {
                            memset(val.raw->data + copy_len, 0, val.raw->size - copy_len);
                        }
                        break;
                    }
                }
            }
            
            // 应用HAVING条件
            bool pass_having = true;
            if (!having_conds_.empty())
            {
                for (const auto &cond : having_conds_)
                {
                    if (!evaluateHavingCondition(value, cond)) {
                        pass_having = false;
                        break;
                    }
                }
            }

            if (pass_having) {
                result_tuples_.emplace_back(key, value);
            }
        }
    }

    // 从记录中提取列值
    Value extractColumnValue(const RmRecord* rm_record, const ColMeta& sel_col) {
        const auto& prev_cols = prev_->cols();
        
        // 查找匹配的列
        auto it = std::find_if(prev_cols.begin(), prev_cols.end(),
            [&](const ColMeta& prev_col) {
                // 如果指定了表名，则表名和列名都要匹配
                if (!sel_col.tab_name.empty()) {
                    return prev_col.tab_name == sel_col.tab_name && prev_col.name == sel_col.name;
                }
                // 否则只匹配列名
                return prev_col.name == sel_col.name;
            });
        
        if (it == prev_cols.end()) {
            throw ColumnNotFoundError(sel_col.tab_name.empty() ? sel_col.name : sel_col.tab_name + "." + sel_col.name);
        }
        
        // 获取列值
        const ColMeta& col_meta = *it;
        Value v;
        v.type = col_meta.type;
        // 这里需要对v.raw做出修改吗？

        if (col_meta.type == TYPE_INT) {
            const int a = *reinterpret_cast<const int *>(rm_record->data + col_meta.offset);
            v.set_int(a);
        } else if (col_meta.type == TYPE_FLOAT) {
            const float a = *reinterpret_cast<const float *>(rm_record->data + col_meta.offset);
            v.set_float(a);
        } else if (col_meta.type == TYPE_STRING) {
            std::string s(rm_record->data + col_meta.offset, col_meta.len);
            v.set_str(s);
        }
        
        return v;
    }

    // 比较两个值
    int compareValues(const Value &lhs, const Value &rhs) {
        if (lhs.type != rhs.type) {
            throw IncompatibleTypeError(coltype2str(lhs.type), coltype2str(rhs.type));
        }

        switch (lhs.type) {
            case TYPE_INT:
                if (lhs.int_val < rhs.int_val) return -1;
                if (lhs.int_val > rhs.int_val) return 1;
                return 0;
            case TYPE_FLOAT: {
                float diff = lhs.float_val - rhs.float_val;
                return (diff < 0) ? -1 : ((diff > 0) ? 1 : 0);
            }
            case TYPE_STRING:
                return lhs.str_val.compare(rhs.str_val);
            default:
                return 0;
        }
    }

    // 评估HAVING条件
    bool evaluateHavingCondition(const AggregateValue& agg_val, const Condition& cond) {
        // 假设HAVING条件中的左侧是聚合函数结果
        if (cond.is_rhs_val && !agg_val.having_values.empty()) {
            const Value& left_val = agg_val.having_values[0];  // 简化：使用第一个聚合值
            const Value& right_val = cond.rhs_val;
            
            if (left_val.type != right_val.type) {
                return false;
            }
            
            int cmp_result = compareValues(left_val, right_val);
            
            switch (cond.op) {
                case OP_EQ: return cmp_result == 0;
                case OP_NE: return cmp_result != 0;
                case OP_LT: return cmp_result < 0;
                case OP_GT: return cmp_result > 0;
                case OP_LE: return cmp_result <= 0;
                case OP_GE: return cmp_result >= 0;
                default: return true;
            }
        }
        
        return true;  // 默认通过
    }
};


