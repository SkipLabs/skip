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
