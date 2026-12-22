create table lj(k integer, lval integer);
create table rj(k integer, rval integer);
create table scores(rval integer, score integer);
insert into lj values (1, 100);
insert into rj values (1, 10), (1, 20), (1, 30);
insert into scores values (10, 1000), (20, 2000), (30, 3000);
create reactive view v_corr_join as
  select lj.k, rj.rval, (select s.score from scores s where s.rval = rj.rval) as sc
  from lj join rj on lj.k = rj.k;
select k, rval, sc from v_corr_join order by rval;

create table items(id integer);
create table cfg(g integer, x integer);
insert into items values (1), (2);
create reactive view v_uncorr_aggr_limit as
  select items.id,
         (select max(x) from cfg) as mx,
         (select max(x) from cfg group by g limit 1) as mx_grp_lim,
         (select x from cfg) as first_x
  from items;
select id, coalesce(mx, -1), coalesce(mx_grp_lim, -1), coalesce(first_x, -1) from v_uncorr_aggr_limit order by id;
insert into cfg values (1, 42);
select id, coalesce(mx, -1), coalesce(mx_grp_lim, -1), coalesce(first_x, -1) from v_uncorr_aggr_limit order by id;
insert into cfg values (1, 99);
select id, coalesce(mx, -1), coalesce(mx_grp_lim, -1), coalesce(first_x, -1) from v_uncorr_aggr_limit order by id;

create table outer_rows(id integer);
create table anchor(a integer);
create table leaf_vals(k integer, x integer);
insert into outer_rows values (1), (2);
insert into anchor values (1);
insert into leaf_vals values (1, 10), (1, 50), (2, 70);
create reactive view v_three_level_corr as
  select o.id,
         (select (select max(t.x) from leaf_vals t where t.k = o.id) from anchor a) as mx
  from outer_rows o;
select id, coalesce(mx, -1) from v_three_level_corr order by id;
insert into leaf_vals values (2, 95);
select id, coalesce(mx, -1) from v_three_level_corr order by id;

create reactive view v_exists_noop as
  select items.id,
         exists (select * from cfg) as has_cfg,
         exists (select 1 from cfg) as has_cfg_const
  from items;
select id, has_cfg, has_cfg_const from v_exists_noop order by id;
delete from cfg;
select id, has_cfg, has_cfg_const from v_exists_noop order by id;
insert into cfg values (2, 7);
select id, has_cfg, has_cfg_const from v_exists_noop order by id;

create view v_exists_plain as
  select items.id, exists (select * from cfg) as has_cfg from items;
select id, has_cfg from v_exists_plain order by id;
drop view v_exists_plain;

create reactive view v_corr_with_join as
  select items.id,
         (select count(*) from lj join rj on lj.k = rj.k where lj.k = items.id) as cnt
  from items;
select id, cnt from v_corr_with_join order by id;
insert into lj values (2, 200);
insert into rj values (2, 40);
select id, cnt from v_corr_with_join order by id;

create table nums(grp integer, v integer);
create table thresh(grp integer, t integer);
insert into thresh values (1, 10), (2, 5), (3, 100);
insert into nums values (1, 3), (1, 7), (1, 20), (2, 10);
create reactive view v_corr_ineq_aggr as
  select thresh.grp,
         (select count(*) from nums n where n.grp = thresh.grp and n.v < thresh.t) as cnt_lt,
         coalesce((select sum(n.v) from nums n where n.grp = thresh.grp and n.v < thresh.t), -1) as sum_lt,
         exists (select 1 from nums n where n.grp = thresh.grp and n.v < thresh.t) as has_lt
  from thresh;
select grp, cnt_lt, sum_lt, has_lt from v_corr_ineq_aggr order by grp;
insert into nums values (2, 2), (3, 50);
select grp, cnt_lt, sum_lt, has_lt from v_corr_ineq_aggr order by grp;
delete from nums where grp = 1 and v < 10;
select grp, cnt_lt, sum_lt, has_lt from v_corr_ineq_aggr order by grp;

create reactive view v_corr_in as
  select thresh.grp
  from thresh
  where thresh.t in (select n.v from nums n where n.grp = thresh.grp);
select grp from v_corr_in order by grp;
insert into nums values (1, 10);
select grp from v_corr_in order by grp;

create reactive view v_outer_groupby_corr as
  select nums.grp,
         count(*) as outer_cnt,
         (select count(*) from thresh th where th.grp = nums.grp) as th_cnt
  from nums
  group by nums.grp;
select grp, outer_cnt, th_cnt from v_outer_groupby_corr order by grp;

create table probes(grp integer);
insert into probes values (1), (99);
create reactive view v_empty_aggr_edge_cases as
  select p.grp,
         (0 in (select count(*) from nums n where n.grp = p.grp)) as zero_in_cnt,
         coalesce((select count(*) from nums n where n.grp = p.grp having count(*) = 0), -1) as having_zero_scalar,
         exists (select count(*) from nums n where n.grp = p.grp having count(*) = 0) as having_zero_exists,
         (0 in (select count(*) from nums n where n.grp = p.grp having count(*) = 0)) as having_zero_in,
         exists (select count(*), max(n.v) from nums n where n.grp = p.grp) as multicol_exists
  from probes p;
select grp, zero_in_cnt, having_zero_scalar, having_zero_exists, having_zero_in, multicol_exists
from v_empty_aggr_edge_cases order by grp;

create table outer_a(id integer);
create table outer_b(id integer);
insert into outer_a values (1);
insert into outer_b values (2);
create reactive view v_nested_a as
  select x.id,
         (select (select max(t.x) from leaf_vals t where t.k = x.id) from anchor a) as mx
  from outer_a x;
create reactive view v_nested_b as
  select x.id,
         (select (select max(t.x) from leaf_vals t where t.k = x.id) from anchor a) as mx
  from outer_b x;
select id, mx from v_nested_a order by id;
select id, mx from v_nested_b order by id;

create table empty_tbl(v integer);
select coalesce(null in (select v from empty_tbl), -1), coalesce(null in (select id from outer_a), -1);

create table null_probes(k integer, x integer);
insert into null_probes values (1, null), (99, null);
select k,
       coalesce(x in (select v from empty_tbl), -1),
       coalesce(x not in (select v from empty_tbl), -1),
       coalesce(x in (select id from outer_a), -1),
       coalesce(x in (select n.v from nums n where n.grp = null_probes.k), -1),
       coalesce(x not in (select n.v from nums n where n.grp = null_probes.k), -1)
from null_probes order by k;

select (1.0 in (select id from outer_a)), (1.5 in (select id from outer_a)), (1.0 in (select count(*) from outer_a));

select p.grp, (0.0 in (select count(*) from empty_tbl e where e.v = p.grp)), (select count(*) + (select 7) from empty_tbl e where e.v = p.grp) from probes p order by grp;

select (select id from outer_a), (1 in (select id from outer_a)), (1.0 in (select id from outer_a));

create reactive view v_corr_in_dup1 as
  select thresh.grp
  from thresh
  where thresh.t in (select n.v from nums n where n.grp = thresh.grp);
create reactive view v_corr_in_dup2 as
  select thresh.grp
  from thresh
  where thresh.t in (select n.v from nums n where n.grp = thresh.grp);
select grp from v_corr_in_dup1 order by grp;
select grp from v_corr_in_dup2 order by grp;
