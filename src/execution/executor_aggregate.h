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
    std::vector<Value> values;        // select 里面的聚合值
    std::vector<Value> having_values; // having 里面的聚合值
    std::vector<int> counts;          // select 中每个聚合函数的计数
    std::vector<int> having_counts;   // having 中每个聚合函数的计数
};

// 聚合键
struct AggregateKey
{
    std::vector<Value> group_bys;

    bool operator<(const AggregateKey &other) const
    {
        if (group_bys.size() != other.group_bys.size())
        {
            return group_bys.size() < other.group_bys.size();
        }

        for (size_t i = 0; i < group_bys.size(); ++i)
        {
            const auto &lhs = group_bys[i];
            const auto &rhs = other.group_bys[i];

            if (lhs.type != rhs.type)
            {
                return lhs.type < rhs.type;
            }

            switch (lhs.type)
            {
            case TYPE_INT:
                if (lhs.int_val != rhs.int_val)
                {
                    return lhs.int_val < rhs.int_val;
                }
                break;
            case TYPE_FLOAT:
                if (lhs.float_val != rhs.float_val)
                {
                    return lhs.float_val < rhs.float_val;
                }
                break;
            case TYPE_STRING:
                if (lhs.str_val != rhs.str_val)
                {
                    return lhs.str_val < rhs.str_val;
                }
                break;
            }
        }
        return false; // 相等
    }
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
                hash ^= std::hash<int>()(value.int_val);
                break;
            case TYPE_FLOAT:
                hash ^= std::hash<float>()(value.float_val);
                break;
            case TYPE_STRING:
                hash ^= std::hash<std::string>()(value.str_val);
                break;
            }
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

// 添加add函数用于数值相加
static inline void add(char *a, const char *b, ColType col_type)
{
    switch (col_type)
    {
    case TYPE_INT:
    {
        const int ai = *reinterpret_cast<const int *>(a);
        const int bi = *reinterpret_cast<const int *>(b);
        const int res = ai + bi;
        memcpy(a, &res, sizeof(int));
        break;
    }
    case TYPE_FLOAT:
    {
        const float af = *reinterpret_cast<const float *>(a);
        const float bf = *reinterpret_cast<const float *>(b);
        const float res = af + bf;
        memcpy(a, &res, sizeof(float));
        break;
    }
    case TYPE_STRING:
    default:
        throw InternalError("Unexpected data type to add！");
    }
}

class AggregateExecutor : public AbstractExecutor
{
private:
    std::unique_ptr<AbstractExecutor> prev_;
    std::vector<ColMeta> sel_cols_;       // 选择的聚合列元数据
    std::vector<AggType> agg_types_;      // 聚合函数类型
    std::vector<ColMeta> group_bys_;      // 分组列元数据
    std::vector<Condition> having_conds_; // HAVING条件
    std::vector<ColMeta> having_cols_;

    // 结果存储
    std::map<AggregateKey, AggregateValue> hash_table_;
    std::map<AggregateKey, AggregateValue>::iterator it_;
    
    // 元数据
    std::vector<ColMeta> cols_; // scan后生成的记录的字段
    size_t len_;                // scan后生成的每条记录的长度

    bool has_group_col_{false};
    bool is_empty_table_{false};

public:
    AggregateExecutor(std::unique_ptr<AbstractExecutor> prev,
                      const std::vector<TabCol> &sel_cols,
                      const std::vector<AggType> &agg_types,
                      const std::vector<TabCol> &group_bys,
                      std::vector<Condition> having_conds,
                      Context *context)
        : prev_(std::move(prev)), agg_types_(agg_types),
          having_conds_(having_conds)
    {
        cols_ = prev_->cols();
        len_ = 0;
        
        // 构建sel_cols_
        for (std::size_t i = 0; i < sel_cols.size(); ++i)
        {
            auto &sel_col = sel_cols[i];
            has_group_col_ |= agg_types_[i] == AGG_COL;
            
            if (agg_types_[i] == AGG_COUNT && sel_col.tab_name.empty() && sel_col.col_name.empty())
            {
                sel_cols_.emplace_back();
                sel_cols_.back().type = TYPE_INT;
                sel_cols_.back().len = sizeof(int);
            }
            else
            {
                sel_cols_.emplace_back(*get_col(cols_, sel_col));
                if (agg_types_[i] == AGG_COUNT && sel_cols_.back().type != TYPE_INT)
                {
                    sel_cols_.back().type = TYPE_INT;
                    sel_cols_.back().len = sizeof(int);
                }
            }
            len_ += sel_cols_.back().len;
        }
        
        // 构建having_cols_
        for (auto &having_cond : having_conds_)
        {
            if (having_cond.agg_type == AGG_COUNT && having_cond.lhs_col.tab_name.empty() && having_cond.lhs_col.col_name.empty())
            {
                having_cols_.emplace_back();
                having_cols_.back().type = TYPE_INT;
                having_cols_.back().len = sizeof(int);
            }
            else
            {
                having_cols_.emplace_back(*get_col(cols_, having_cond.lhs_col));
                if (having_cond.agg_type == AGG_COUNT)
                {
                    having_cols_.back().type = TYPE_INT;
                    having_cols_.back().len = sizeof(int);
                }
                else if (having_cond.agg_type == AGG_AVG)
                {
                    having_cols_.back().type = TYPE_FLOAT;
                    having_cols_.back().len = sizeof(float);
                }
            }
        }

        // 构建group_bys_
        for (auto &group_by : group_bys)
        {
            group_bys_.emplace_back(*get_col(cols_, group_by));
        }

        context_ = context;
    }

    void beginTuple() override
    {
        hash_table_.clear();
        prev_->beginTuple();

        while (!prev_->is_end())
        {
            auto record = prev_->Next();
            if (!record)
            {
                prev_->nextTuple();
                continue;
            }

            // 提取GROUP BY键
            std::vector<Value> keys;
            for (auto &group_by : group_bys_)
            {
                keys.emplace_back(extractColumnValue(record.get(), group_by));
            }

            // 提取SELECT聚合值
            std::vector<Value> values;
            for (std::size_t i = 0; i < agg_types_.size(); ++i)
            {
                if (agg_types_[i] == AGG_COUNT)
                {
                    Value v;
                    v.set_int(1);
                    v.init_raw(sizeof(int));
                    values.emplace_back(v);
                }
                else if (agg_types_[i] == AGG_AVG)
                {
                    values.emplace_back(extractColumnValue(record.get(), sel_cols_[i]));
                }
                else if (agg_types_[i] != AGG_COL)
                {
                    values.emplace_back(extractColumnValue(record.get(), sel_cols_[i]));
                }
                else
                {
                    values.emplace_back();
                }
            }

            // 提取HAVING聚合值
            std::vector<Value> having_values;
            for (std::size_t i = 0; i < having_conds_.size(); ++i)
            {
                if (having_conds_[i].agg_type == AGG_COUNT)
                {
                    Value v;
                    v.set_int(1);
                    v.init_raw(sizeof(int));
                    having_values.emplace_back(v);
                }
                else if (having_conds_[i].agg_type == AGG_AVG) 
                {
                    having_values.emplace_back(extractColumnValue(record.get(), having_cols_[i]));
                }
                else
                {
                    having_values.emplace_back(extractColumnValue(record.get(), having_cols_[i]));
                }
            }

            insertCombine({keys}, {values, having_values, {}, {}});
            prev_->nextTuple();
        }

        // 计算最终的聚合结果（包括AVG）
        for (auto &[key, agg_val] : hash_table_)
        {
            // 处理SELECT中的AVG聚合
            for (std::size_t i = 0; i < agg_types_.size(); ++i)
            {
                if (agg_types_[i] == AGG_AVG && agg_val.counts[i] > 0)
                {
                    auto &value = agg_val.values[i];
                    // AVG结果统一转换为float类型
                    float sum_value = 0.0f;
                    if (value.type == TYPE_INT)
                    {
                        const int *intPtr = reinterpret_cast<const int *>(value.raw->data);
                        sum_value = static_cast<float>(*intPtr);
                    }
                    else if (value.type == TYPE_FLOAT)
                    {
                        const float *floatPtr = reinterpret_cast<const float *>(value.raw->data);
                        sum_value = *floatPtr;
                    }
                    const float res = sum_value / agg_val.counts[i];
                    memcpy(value.raw->data, &res, sizeof(float));
                }
            }
            
            // 处理HAVING中的AVG聚合
            for (std::size_t i = 0; i < having_conds_.size(); ++i)
            {
                if (having_conds_[i].agg_type == AGG_AVG && agg_val.having_counts[i] > 0)
                {
                    auto &having_value = agg_val.having_values[i];
                    // AVG结果统一转换为float类型
                    float sum_value = 0.0f;
                    if (having_value.type == TYPE_INT)
                    {
                        const int *intPtr = reinterpret_cast<const int *>(having_value.raw->data);
                        sum_value = static_cast<float>(*intPtr);
                    }
                    else if (having_value.type == TYPE_FLOAT)
                    {
                        const float *floatPtr = reinterpret_cast<const float *>(having_value.raw->data);
                        sum_value = *floatPtr;
                    }
                    const float res = sum_value / agg_val.having_counts[i];
                    memcpy(having_value.raw->data, &res, sizeof(float));
                }
            }
        }

        it_ = hash_table_.begin();

        // 处理空表情况
        if (it_ == hash_table_.end())
        {
            if (!group_bys_.empty() && has_group_col_)
            {
                return;
            }
            is_empty_table_ = true;
        }

        // 应用HAVING条件
        while (it_ != hash_table_.end())
        {
            if (passesHavingConditions(it_->second))
            {
                break;
            }
            ++it_;
        }
    }

    void nextTuple() override
    {
        if (is_empty_table_)
        {
            is_empty_table_ = false;
            return;
        }
        ++it_;
        while (it_ != hash_table_.end())
        {
            if (passesHavingConditions(it_->second))
            {
                break;
            }
            ++it_;
        }
    }

    std::unique_ptr<RmRecord> Next() override
    {
        auto record = std::make_unique<RmRecord>(len_);
        
        if (is_empty_table_)
        {
            // 处理空表的默认聚合值
            int offset = 0;
            for (std::size_t i = 0; i < agg_types_.size(); ++i)
            {
                if (agg_types_[i] == AGG_COUNT)
                {
                    int zero = 0;
                    memcpy(record->data + offset, &zero, sizeof(int));
                    offset += sizeof(int);
                }
            }
            return record;
        }

        int offset = 0;

        // 输出GROUP BY列
        if (has_group_col_)
        {
            for (std::size_t i = 0; i < group_bys_.size(); ++i)
            {
                auto &key = it_->first.group_bys[i];
                memcpy(record->data + offset, key.raw->data, group_bys_[i].len);
                offset += group_bys_[i].len;
            }
        }

        // 输出聚合结果
        for (std::size_t i = 0; i < agg_types_.size(); ++i)
        {
            auto &value = it_->second.values[i];
            if (agg_types_[i] == AGG_COL)
            {
                continue;
            }
            
            else if (agg_types_[i] == AGG_COUNT )
            {
                memcpy(record->data + offset, &value.int_val, sel_cols_[i].len);
            }
            else
            {
                memcpy(record->data + offset, value.raw->data, sel_cols_[i].len);
            }
            offset += sel_cols_[i].len;
        }

        return record;
    }

    Rid &rid() override { return _abstract_rid; }

    bool is_end() const override
    {
        if (is_empty_table_)
        {
            return false;
        }
        return it_ == hash_table_.end();
    }

    const std::vector<ColMeta> &cols() const override { return sel_cols_; }

    size_t tupleLen() const override { return len_; }

    std::string getType() override { return "AggregateExecutor"; }

private:
    // 检查是否通过HAVING条件
    bool passesHavingConditions(const AggregateValue &agg_val)
    {
        for (std::size_t i = 0; i < having_conds_.size(); ++i)
        {
            Value having_result = agg_val.having_values[i];
            if (!cmp_cond(having_result, having_conds_[i].rhs_val, having_conds_[i]))
            {
                return false;
            }
        }
        return true;
    }

    // 判断是否满足单个谓词条件
    static bool cmp_cond(const Value &l_rec, const Value &r_rec, const Condition &cond)
    {
        if (l_rec.type != r_rec.type)
        {
            throw IncompatibleTypeError(coltype2str(l_rec.type), coltype2str(r_rec.type));
        }
        
        int cmp;
        // 特殊处理COUNT聚合：如果是COUNT聚合结果，直接使用int_val比较
        if (cond.agg_type == AGG_COUNT && l_rec.type == TYPE_INT)
        {
            if (l_rec.int_val < r_rec.int_val) cmp = -1;
            else if (l_rec.int_val > r_rec.int_val) cmp = 1;
            else cmp = 0;
        }
        else
        {
            cmp = compare(l_rec.raw->data, r_rec.raw->data, l_rec.str_val.size(), l_rec.type);
        }
        
        switch (cond.op)
        {
        case OP_EQ: return cmp == 0;
        case OP_NE: return cmp != 0;
        case OP_LT: return cmp < 0;
        case OP_GT: return cmp > 0;
        case OP_LE: return cmp <= 0;
        case OP_GE: return cmp >= 0;
        default:
            throw InternalError("Unexpected op type！");
        }
    }

    // 从记录中提取列值
    Value extractColumnValue(const RmRecord *rm_record, const ColMeta &col_meta)
    {
        Value v;
        v.type = col_meta.type;
        if (col_meta.type == TYPE_INT)
        {
            const int a = *reinterpret_cast<const int *>(rm_record->data + col_meta.offset);
            v.set_int(a);
        }
        else if (col_meta.type == TYPE_FLOAT)
        {
            const float a = *reinterpret_cast<const float *>(rm_record->data + col_meta.offset);
            v.set_float(a);
        }
        else if (col_meta.type == TYPE_STRING)
        {
            std::string s(rm_record->data + col_meta.offset, col_meta.len);
            v.set_str(s);
        }
        v.init_raw(col_meta.len);
        return v;
    }

    // 生成初始聚合值
    AggregateValue generateInitialAggregateValue(const AggregateValue &input)
    {
        std::vector<Value> values;
        std::vector<Value> having_values;
        std::vector<int> counts(agg_types_.size(), 0);
        std::vector<int> having_counts(having_conds_.size(), 0);
        
        for (std::size_t i = 0; i < agg_types_.size(); ++i)
        {
            switch (agg_types_[i])
            {
            case AGG_COUNT:
            {
                Value v;
                v.set_int(1);
                v.init_raw(sizeof(int));
                values.emplace_back(v);
                counts[i] = 1;
                break;
            }
            case AGG_AVG:
                values.emplace_back(input.values[i]);
                counts[i] = 1;
                break;
            case AGG_MAX:
            case AGG_MIN:
            case AGG_SUM:
                values.emplace_back(input.values[i]);
                break;
            case AGG_COL:
                values.emplace_back();
                break;
            }
        }

        for (std::size_t i = 0; i < having_conds_.size(); ++i)
        {
            switch (having_conds_[i].agg_type)
            {
            case AGG_COUNT:
            {
                Value v;
                v.set_int(1);
                v.init_raw(sizeof(int));
                having_values.emplace_back(v);
                having_counts[i] = 1;
                break;
            }
            case AGG_AVG:
                having_values.emplace_back(input.having_values[i]);
                having_counts[i] = 1;
                break;
            case AGG_MAX:
            case AGG_MIN:
            case AGG_SUM:
                having_values.emplace_back(input.having_values[i]);
                break;
            }
        }

        return {values, having_values, counts, having_counts};
    }

    void combineAggregateValues(AggregateValue *result, const AggregateValue &input)
    {
        for (std::size_t i = 0; i < agg_types_.size(); i++)
        {
            switch (agg_types_[i])
            {
            case AGG_COUNT:
                result->values[i].int_val += 1;
                result->counts[i]++;
                break;
            case AGG_AVG:
            {
                auto &lhs = result->values[i];
                const auto &rhs = input.values[i];
                add(lhs.raw->data, rhs.raw->data, lhs.type);
                result->counts[i]++;
                break;
            }
            case AGG_MAX:
            {
                auto &lhs = result->values[i];
                auto &rhs = input.values[i];
                if (compare(lhs.raw->data, rhs.raw->data, lhs.str_val.size(), lhs.type) < 0)
                {
                    lhs = rhs;
                }
                break;
            }
            case AGG_MIN:
            {
                auto &lhs = result->values[i];
                const auto &rhs = input.values[i];
                if (compare(lhs.raw->data, rhs.raw->data, lhs.str_val.size(), lhs.type) > 0)
                {
                    lhs = rhs;
                }
                break;
            }
            case AGG_SUM:
            {
                auto &lhs = result->values[i];
                const auto &rhs = input.values[i];
                add(lhs.raw->data, rhs.raw->data, lhs.type);
                break;
            }
            case AGG_COL:
                break;
            }
        }

        for (std::size_t i = 0; i < having_conds_.size(); i++)
        {
            switch (having_conds_[i].agg_type)
            {
                case AGG_COUNT:
                    result->having_values[i].int_val += 1;
                    result->having_counts[i]++;
                    break;
                case AGG_AVG:
                {
                    auto &lhs = result->having_values[i];
                    const auto &rhs = input.having_values[i];
                    add(lhs.raw->data, rhs.raw->data, lhs.type);
                    result->having_counts[i]++;
                    break;
                }
                case AGG_MAX:
                {
                    auto &lhs = result->having_values[i];
                    auto &rhs = input.having_values[i];
                    if (compare(lhs.raw->data, rhs.raw->data, lhs.str_val.size(), lhs.type) < 0)
                    {
                        lhs = rhs;
                    }
                    break;
                }
                case AGG_MIN:
                {
                    auto &lhs = result->having_values[i];
                    const auto &rhs = input.having_values[i];
                    if (compare(lhs.raw->data, rhs.raw->data, lhs.str_val.size(), lhs.type) > 0)
                    {
                        lhs = rhs;
                    }
                    break;
                }
                case AGG_SUM:
                {
                    auto &lhs = result->having_values[i];
                    const auto &rhs = input.having_values[i];
                    add(lhs.raw->data, rhs.raw->data, lhs.type);
                    break;
                }
            }
        }
    }

    void insertCombine(const AggregateKey &agg_key, const AggregateValue &agg_val)
    {
        if (hash_table_.count(agg_key) == 0)
        {
            hash_table_.emplace(agg_key, generateInitialAggregateValue(agg_val));
        }
        else
        {
            combineAggregateValues(&hash_table_[agg_key], agg_val);
        }
    }
};
