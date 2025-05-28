-- Lab3-查询执行  测试点1: 尝试建表
create table student (id int, name char(32), major char(32));
create table grade (course char(32), student_id int, score float);
show tables;
drop table student;
show tables;
create table grade (id int);
drop table t;
show tables;
-- 删除下面3条语句的原因是跳过了索引实验
-- create index grade(id);
-- create index grade(student_id);
-- create index student(id);

drop table grade;

SELECT COUNT(*) FROM test_table;

-- 基本聚合函数测试
create table grade (id int, course char(10), score float);
insert into grade values (1, 'Math', 90.5);
insert into grade values (2, 'Physics', 85.0);
insert into grade values (3, 'Chemistry', 92.0);
insert into grade values (4, 'Biology', 88.5);

-- 测试带别名的聚合函数
select MAX(id) as max_id from grade;
select MIN(score) as min_score from grade;
select COUNT(*) as total_count from grade;
select AVG(score) as avg_score from grade;
select SUM(score) as total_score from grade;

-- 测试不带别名的聚合函数
select MAX(id) from grade;
select COUNT(*) from grade;
