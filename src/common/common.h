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

#include <cassert>
#include <cstring>
#include <memory>
#include <sstream>
#include <set>
#include <string>
#include <utility>
#include <vector>
#include <parser/ast.h>

#include "defs.h"
#include "record/rm_defs.h"

class Plan;
// 这里使用前置声明避免头文件互相包含 common.h - analyze.h
class Query;
class AbstractExecutor;

struct TabCol {
    std::string tab_name;
    std::string col_name;

    friend bool operator<(const TabCol &x, const TabCol &y) {
        return std::make_pair(x.tab_name, x.col_name) < std::make_pair(y.tab_name, y.col_name);
    }
};

struct Value {
    ColType type;  // type of value
    union {
        int int_val;      // int value
        float float_val;  // float value
    };
    std::string str_val;  // string value

    std::shared_ptr<RmRecord> raw;  // raw record buffer

    void set_int(int int_val_) {
        type = TYPE_INT;
        int_val = int_val_;
    }

    void set_float(float float_val_) {
        type = TYPE_FLOAT;
        float_val = float_val_;
    }

    void set_str(std::string str_val_) {
        type = TYPE_STRING;
        str_val = std::move(str_val_);
    }
    
    // 添加类型转换方法
    Value convert_to_float() const {
        if (type == TYPE_INT) {
            Value float_val;
            float_val.set_float(static_cast<float>(int_val));
            return float_val;
        } else if (type == TYPE_FLOAT) {
            return *this;  // 已经是浮点数
        } else {
            throw IncompatibleTypeError(coltype2str(type), "FLOAT");
        }
    }
    
    // 检查是否可以转换为指定类型
    bool can_convert_to(ColType target_type) const {
        if (type == target_type) return true;
        if (type == TYPE_INT && target_type == TYPE_FLOAT) return true;
        return false;
    }

    void init_raw(int len) {
        assert(raw == nullptr);
        raw = std::make_shared<RmRecord>(len);
        if (type == TYPE_INT) {
            assert(len == sizeof(int));
            *(int *)(raw->data) = int_val;
        } else if (type == TYPE_FLOAT) {
            assert(len == sizeof(float));
            *(float *)(raw->data) = float_val;
        } else if (type == TYPE_STRING) {
            if (len < (int)str_val.size()) {
                throw StringOverflowError();
            }
            memset(raw->data, 0, len);
            memcpy(raw->data, str_val.c_str(), str_val.size());
        }
    }
    
    bool operator==(const Value &other) const
    {
        if (type != other.type)
            return false;
        switch (type)
        {
        case TYPE_INT:
            return int_val == other.int_val;
        case TYPE_FLOAT:
            return float_val == other.float_val;
        case TYPE_STRING:
            return str_val == other.str_val;
        default:
            return false;
        }
    }

    std::string to_string() const 
    {
        std::ostringstream oss;
        switch (type) {
            case TYPE_INT:
                oss << int_val;  // int 类型直接转为字符串
                break;
            case TYPE_FLOAT:
                oss << float_val;  // float 类型直接转为字符串
                break;
            case TYPE_STRING:
                oss << str_val;  // string 类型直接转为字符串
                break;
            default:
                oss << "Unknown Type";  // 默认情况下，类型未知时返回 "Unknown Type"
                break;
        }
        return oss.str();  // 返回转换后的字符串
    }

};

enum CompOp
{
    OP_INVALID,
    OP_IN,
    OP_EQ,
    OP_NE,
    OP_LT,
    OP_LE,
    OP_GT,
    OP_GE
};

struct Condition
{
    AggType agg_type;
    TabCol lhs_col;                         // left-hand side column
    CompOp op;                              // comparison operator
    bool is_rhs_val;                        // true if right-hand side is a value (not a column)
    bool is_sub_query;                      // 是否是子查询
    std::shared_ptr<Query> sub_query;       // 子查询
    std::shared_ptr<Plan> sub_query_plan;   // 子查询计划
    std::shared_ptr<AbstractExecutor> prev; // 子查询算子
    TabCol rhs_col;                         // right-hand side column
    Value rhs_val;                          // right-hand side value
    std::vector<Value> rhs_value_list;      // 值列表
};

struct SetClause {
    TabCol lhs;
    Value rhs;
};