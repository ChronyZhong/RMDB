%{
#include "ast.h"
#include "yacc.tab.h"
#include <iostream>
#include <memory>

int yylex(YYSTYPE *yylval, YYLTYPE *yylloc);

void yyerror(YYLTYPE *locp, const char* s) {
    std::cerr << "Parser Error at line " << locp->first_line << " column " << locp->first_column << ": " << s << std::endl;
}

using namespace ast;
%}

// request a pure (reentrant) parser
%define api.pure full
// enable location in error handler
%locations
// enable verbose syntax error message
%define parse.error verbose

// keywords
%token SHOW TABLES CREATE TABLE DROP DESC INSERT INTO VALUES DELETE FROM ASC ORDER BY
WHERE UPDATE SET SELECT INT CHAR FLOAT INDEX AND JOIN SEMI ON EXIT HELP TXN_BEGIN TXN_COMMIT TXN_ABORT TXN_ROLLBACK ORDER_BY ENABLE_NESTLOOP ENABLE_SORTMERGE
COUNT MAX MIN SUM AVG AS GROUP HAVING IN STATIC_CHECKPOINT

// non-keywordsAVG
%token LEQ NEQ GEQ T_EOF

// type-specific tokens
%token <sv_str> IDENTIFIER VALUE_STRING
%token <sv_int> VALUE_INT
%token <sv_float> VALUE_FLOAT
%token <sv_bool> VALUE_BOOL

// specify types for non-terminal symbol
%type <sv_node> stmt dbStmt ddl dml txnStmt setStmt
%type <sv_field> field
%type <sv_fields> fieldList
%type <sv_type_len> type
%type <sv_comp_op> op
%type <sv_expr> expr
%type <sv_val> value
%type <sv_vals> valueList
%type <sv_str> tbName colName alias asClause
%type <sv_strs> tableList colNameList
%type <sv_join_table> joinTable
%type <sv_join_tables> joinTableList
%type <sv_col> col
%type <sv_cols> colList group_by_clause
%type <sv_bound> select_item
%type <sv_bounds> select_list
%type <sv_havings> having_clause having_clauses
%type <sv_set_clause> setClause
%type <sv_set_clauses> setClauses
%type <sv_cond> condition
%type <sv_conds> whereClause optWhereClause
%type <sv_orderby>  order_clause opt_order_clause
%type <sv_orderby_dir> opt_asc_desc
%type <sv_setKnobType> set_knob_type

%%
start:
        stmt ';'
    {
        parse_tree = $1;
        YYACCEPT;
    }
    |   HELP
    {
        parse_tree = std::make_shared<Help>();
        YYACCEPT;
    }
    |   EXIT
    {
        parse_tree = nullptr;
        YYACCEPT;
    }
    |   T_EOF
    {
        parse_tree = nullptr;
        YYACCEPT;
    }
    ;

stmt:
        dbStmt
    |   ddl
    |   dml
    |   txnStmt
    |   setStmt
    ;

txnStmt:
        TXN_BEGIN
    {
        $$ = std::make_shared<TxnBegin>();
    }
    |   TXN_COMMIT
    {
        $$ = std::make_shared<TxnCommit>();
    }
    |   TXN_ABORT
    {
        $$ = std::make_shared<TxnAbort>();
    }
    | TXN_ROLLBACK
    {
        $$ = std::make_shared<TxnRollback>();
    }
    ;

dbStmt:
        SHOW TABLES
    {
        $$ = std::make_shared<ShowTables>();
    }
    |   SHOW INDEX FROM tbName
    {
        $$ = std::make_shared<ShowIndexs>($4);
    }
    ;

setStmt:
        SET set_knob_type '=' VALUE_BOOL
    {
        $$ = std::make_shared<SetStmt>($2, $4);
    }
    ;

ddl:
        CREATE TABLE tbName '(' fieldList ')'
    {
        $$ = std::make_shared<CreateTable>($3, $5);
    }
    |   CREATE STATIC_CHECKPOINT
    {
        $$ = std::make_shared<CreateStaticCheckpoint>();
    }
    |   DROP TABLE tbName
    {
        $$ = std::make_shared<DropTable>($3);
    }
    |   DESC tbName
    {
        $$ = std::make_shared<DescTable>($2);
    }
    |   CREATE INDEX tbName '(' colNameList ')'
    {
        $$ = std::make_shared<CreateIndex>($3, $5);
    }
    |   DROP INDEX tbName '(' colNameList ')'
    {
        $$ = std::make_shared<DropIndex>($3, $5);
    }
    ;

dml:
        INSERT INTO tbName VALUES '(' valueList ')'
    {
        $$ = std::make_shared<InsertStmt>($3, $6);
    }
    |   DELETE FROM tbName optWhereClause
    {
        $$ = std::make_shared<DeleteStmt>($3, $4);
    }
    |   UPDATE tbName SET setClauses optWhereClause
    {
        $$ = std::make_shared<UpdateStmt>($2, $4, $5);
    }    |   SELECT select_list FROM joinTableList optWhereClause group_by_clause having_clauses opt_order_clause
    {
        // Convert joinTableList to tabs and jointree
        std::vector<std::string> tabs;
        std::vector<std::shared_ptr<JoinExpr>> jointree;
        
        for (size_t i = 0; i < $4.size(); ++i) {
            tabs.push_back($4[i]->table_name);
            
            // Create JoinExpr for each join (except the first table)
            if (i > 0) {
                std::string left_table = (i == 1) ? $4[0]->table_name : "";  // First join uses first table
                JoinType join_type = $4[i]->join_type;
                  auto join_expr = std::make_shared<JoinExpr>(
                    left_table,
                    $4[i]->table_name,
                    $4[i]->conds,  // Use ON conditions from JoinTable
                    join_type
                );
                jointree.push_back(join_expr);
            }
        }
        
        auto select_stmt = std::make_shared<SelectStmt>($2, tabs, $5, $6, $7, $8);
        select_stmt->jointree = jointree;
        $$ = std::static_pointer_cast<Expr>(select_stmt);
    }
    ;

fieldList:
        field
    {
        $$ = std::vector<std::shared_ptr<Field>>{$1};
    }
    |   fieldList ',' field
    {
        $$.push_back($3);
    }
    ;

colNameList:
        colName
    {
        $$ = std::vector<std::string>{$1};
    }
    | colNameList ',' colName
    {
        $$.push_back($3);
    }
    ;

field:
        colName type
    {
        $$ = std::make_shared<ColDef>($1, $2);
    }
    ;

type:
        INT
    {
        $$ = std::make_shared<TypeLen>(SV_TYPE_INT, sizeof(int));
    }
    |   CHAR '(' VALUE_INT ')'
    {
        $$ = std::make_shared<TypeLen>(SV_TYPE_STRING, $3);
    }
    |   FLOAT
    {
        $$ = std::make_shared<TypeLen>(SV_TYPE_FLOAT, sizeof(float));
    }
    ;

valueList:
        value
    {
        $$ = std::vector<std::shared_ptr<Value>>{$1};
    }
    |   valueList ',' value
    {
        $$.push_back($3);
    }
    ;

value:
        VALUE_INT
    {
        $$ = std::make_shared<IntLit>($1);
    }
    |   VALUE_FLOAT
    {
        $$ = std::make_shared<FloatLit>($1);
    }
    |   VALUE_STRING
    {
        $$ = std::make_shared<StringLit>($1);
    }
    |   VALUE_BOOL
    {
        $$ = std::make_shared<BoolLit>($1);
    }
    ;

condition:
        col op expr
    {
        $$ = std::make_shared<BinaryExpr>($1, $2, $3);
    }
    |   col op '(' valueList ')'
    {
        $$ = std::make_shared<BinaryExpr>($1, $2, $4);
    }
    |   select_item op expr
    {
        $$ = std::make_shared<BinaryExpr>($1, $2, $3);
    }
    ;

optWhereClause:
        /* epsilon */ { /* ignore*/ }
    |   WHERE whereClause
    {
        $$ = $2;
    }
    ;

whereClause:
        condition 
    {
        $$ = std::vector<std::shared_ptr<BinaryExpr>>{$1};
    }
    |   whereClause AND condition
    {
        $$.push_back($3);
    }
    ;

col:
        tbName '.' colName
    {
        $$ = std::make_shared<Col>($1, $3);
    }
    |   colName
    {
        $$ = std::make_shared<Col>("", $1);
    }
    ;

colList:
        col
    {
        $$ = std::vector<std::shared_ptr<Col>>{$1};
    }
    |   colList ',' col
    {
        $$.push_back($3);
    }
    ;

op:
        '='
    {
        $$ = SV_OP_EQ;
    }
    |   '<'
    {
        $$ = SV_OP_LT;
    }
    |   '>'
    {
        $$ = SV_OP_GT;
    }
    |   NEQ
    {
        $$ = SV_OP_NE;
    }
    |   LEQ
    {
        $$ = SV_OP_LE;
    }
    |   GEQ
    {
        $$ = SV_OP_GE;
    }
    |   IN
    {
        $$ = SV_OP_IN;
    }
    ;

expr:
        value
    {
        $$ = std::static_pointer_cast<Expr>($1);
    }
    |   col
    {
        $$ = std::static_pointer_cast<Expr>($1);
    }    |   '(' SELECT select_list FROM joinTableList optWhereClause group_by_clause having_clauses opt_order_clause ')'
    {
        // Convert joinTableList to tabs and jointree for subquery
        std::vector<std::string> tabs;
        std::vector<std::shared_ptr<JoinExpr>> jointree;
        
        for (size_t i = 0; i < $5.size(); ++i) {
            tabs.push_back($5[i]->table_name);
            
            // Create JoinExpr for each join (except the first table)
            if (i > 0) {
                std::string left_table = (i == 1) ? $5[0]->table_name : "";  // First join uses first table
                JoinType join_type = $5[i]->join_type;
                
                auto join_expr = std::make_shared<JoinExpr>(
                    left_table,
                    $5[i]->table_name,
                    std::vector<std::shared_ptr<BinaryExpr>>{},  // No ON conditions for now
                    join_type
                );
                jointree.push_back(join_expr);
            }
        }
        
        auto select_stmt = std::make_shared<SelectStmt>($3, tabs, $6, $7, $8, $9);
        select_stmt->jointree = jointree;
        $$ = select_stmt;
    }
    ;

setClauses:
        setClause
    {
        $$ = std::vector<std::shared_ptr<SetClause>>{$1};
    }
    |   setClauses ',' setClause
    {
        $$.push_back($3);
    }
    ;

setClause:
        colName '=' value
    {
        $$ = std::make_shared<SetClause>($1, $3);
    }
    ;

asClause:
        AS alias
    {
        $$ = $2;
    }
    |   { $$ = ""; }
    ;

select_item:
        col asClause
    {
        $$ = std::make_shared<BoundExpr>($1, AGG_COL, $2);
    }
    |   COUNT '(' '*' ')' asClause
    {
        $$ = std::make_shared<BoundExpr>(std::make_shared<Col>("", ""), AGG_COUNT, $5);
    }
    |   COUNT '(' col ')' asClause
    {
        $$ = std::make_shared<BoundExpr>($3, AGG_COUNT, $5);
    }
    |   MAX '(' col ')' asClause
    {
        $$ = std::make_shared<BoundExpr>($3, AGG_MAX, $5);
    }
    |   MIN '(' col ')' asClause
    {
        $$ = std::make_shared<BoundExpr>($3, AGG_MIN, $5);
    }
    |   SUM '(' col ')' asClause
    {
        $$ = std::make_shared<BoundExpr>($3, AGG_SUM, $5);
    }
    |   AVG '(' col ')' asClause
    {
        $$ = std::make_shared<BoundExpr>($3, AGG_AVG, $5);
    }
    ;

select_list:
        '*'
    {
        $$ = {};
    }
    |   select_item
    {
        $$ = std::vector<std::shared_ptr<BoundExpr>>{$1};
    }
    |   select_list ',' select_item
    {
        $$.push_back($3);
    }
    ;

tableList:
        tbName
    {
        $$ = std::vector<std::string>{$1};
    }
    |   tableList ',' tbName
    {
        $$.push_back($3);
    }
    |   tableList JOIN tbName
    {
        $$.push_back($3);
    }
    |   tableList SEMI JOIN tbName
    {
        $$.push_back($4);
    }
    ;

joinTable:
        tbName
    {
        $$ = std::make_shared<JoinTable>($1, INNER_JOIN);
    }
    ;

joinTableList:
        joinTable
    {
        $$ = std::vector<std::shared_ptr<JoinTable>>{$1};
    }
    |   joinTableList ',' joinTable
    {
        $3->join_type = INNER_JOIN;
        $$.push_back($3);
    }
    |   joinTableList JOIN joinTable
    {
        $3->join_type = INNER_JOIN;
        $$.push_back($3);
    }
    |   joinTableList JOIN joinTable ON whereClause
    {
        $3->join_type = INNER_JOIN;
        $3->conds = $5;
        $$.push_back($3);
    }
    |   joinTableList SEMI JOIN joinTable
    {
        $4->join_type = SEMI_JOIN;
        $$.push_back($4);
    }
    |   joinTableList SEMI JOIN joinTable ON whereClause
    {
        $4->join_type = SEMI_JOIN;
        $4->conds = $6;
        $$.push_back($4);
    }
    ;

opt_order_clause:
    ORDER BY order_clause      
    { 
        $$ = $3; 
    }
    |   /* epsilon */ { /* ignore*/ }
    ;

order_clause:
      col  opt_asc_desc 
    { 
        std::vector<std::shared_ptr<Col>> cols = {$1};
        std::vector<OrderByDir> dirs = {$2};
        $$ = std::make_shared<OrderBy>(std::move(cols), std::move(dirs));
    }
    | order_clause ',' col opt_asc_desc
    {
        $1->cols.push_back($3);
        $1->orderby_dirs.push_back($4);
        $$ = $1;
    }
    ;

opt_asc_desc:
    ASC          { $$ = OrderBy_ASC;     }
    |  DESC      { $$ = OrderBy_DESC;    }
    |       { $$ = OrderBy_DEFAULT; }
    ;    

group_by_clause:
        GROUP BY colList
    {
        $$ = $3;
    }
    |   /* epsilon */ { /* ignore*/ }
    ;

having_clause:
        select_item op expr
    {
        $$.emplace_back(std::make_shared<HavingExpr>($1, $2, $3));
    }
    |   having_clause AND select_item op expr
    {
        $$.emplace_back(std::make_shared<HavingExpr>($3, $4, $5));
    }
    |   /* epsilon */ { /* ignore*/ }
    ;

having_clauses:
        HAVING having_clause
    {
        $$ = $2;
    }
    |   /* epsilon */ { /* ignore*/ }
    ;

set_knob_type:
    ENABLE_NESTLOOP { $$ = EnableNestLoop; }
    |   ENABLE_SORTMERGE { $$ = EnableSortMerge; }
    ;

tbName: IDENTIFIER;

colName: IDENTIFIER;

alias: IDENTIFIER;
%%
