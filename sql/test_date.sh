#!/bin/bash

if [ -z "$SKDB_BIN" ]; then
    if [ -z "$SKARGO_PROFILE" ]; then
        SKARGO_PROFILE=dev
    fi
    SKDB_BIN="skargo run -q --profile $SKARGO_PROFILE -- "
fi

pass() { printf "%-44s OK\n" "$1:"; }
fail() { printf "%-44s FAILED\n" "$1:"; }

SKDB=$SKDB_BIN
LC_TIME=C

DATE_TMP_DIR=$(mktemp -d)
trap 'rm -rf "$DATE_TMP_DIR"' EXIT

export SKDB LC_TIME DATE_TMP_DIR

mkdir -p "test/dates"
rm -f test/dates/*.diff

if [ ! -f "test/dates/valid_date_list3.txt" ]; then
  for y in {1900..2100}; do
      for m in {1..12}; do
          if [[ "$m" -lt "10" ]];
          then
              mm="0$m"
          else
              mm="$m"
          fi
          for d in {1..31}; do
              if [[ "$d" -lt "10" ]];
              then
                  dd="0$d"
              else
                  dd="$d"
              fi
              date -d "$y-$mm-$dd"  +"%Y-%m-%d" &> /dev/null
              if [ $? -eq 0 ]
              then
                echo "$y-$mm-$dd"
              fi
          done
      done
  done > "test/dates/valid_date_list3.txt"
fi

if [ ! -f "test/dates/valid_date_list.txt" ]; then
  while IFS="-" read -r y mm dd
  do
    if ((y >= 1990 && y <= 2020)); then
      echo "$y-$mm-$dd"
    fi
  done < "test/dates/valid_date_list3.txt" > "test/dates/valid_date_list.txt"
fi


if [ ! -f "test/dates/valid_date_list2.txt" ]; then
  while IFS="-" read -r y mm dd
  do
    if ((y >= 1995 && y <= 2005)); then
      echo "$y-$mm-$dd"
    fi
  done < "test/dates/valid_date_list.txt" > "test/dates/valid_date_list2.txt"
fi

if [ ! -f "test/dates/days.sql" ]; then
  while IFS="" read -r d || [ -n "$d" ]
  do
    echo "select strftime('%Y-%m-%d %H:%M:%S', '$d');"
  done < "test/dates/valid_date_list3.txt" > "test/dates/days.sql"
fi

if [ ! -f "test/dates/weeknumbers.sql" ]; then
  while IFS="" read -r d || [ -n "$d" ]
  do
    echo "select strftime('%Y-%m-%d: %W', '$d');"
  done < "test/dates/valid_date_list.txt" > "test/dates/weeknumbers.sql"
fi

if [ ! -f "test/dates/plus_one_day.sql" ]; then
  while IFS="" read -r d || [ -n "$d" ]
  do
    echo "select strftime('%Y-%m-%d %H:%M:%S', '$d', '+1 day');"
  done < "test/dates/valid_date_list.txt" > "test/dates/plus_one_day.sql"
fi

if [ ! -f "test/dates/minus_one_day.sql" ]; then
  while IFS="" read -r d || [ -n "$d" ]
  do
    echo "select strftime('%Y-%m-%d %H:%M:%S', '$d', '-1 day');"
  done < "test/dates/valid_date_list.txt" > "test/dates/minus_one_day.sql"
fi

run_test () {
  local base out res diff
  base=$(basename "$1")
  out="$DATE_TMP_DIR/$base.out"
  res="$DATE_TMP_DIR/$base.res"
  cat "$1" | $SKDB --always-allow-joins | sort > "$out"
  cat "$1" | sqlite3 | sort > "$res"
  diff=$(diff -u "$out" "$res")
  if [ "$diff" == "" ]; then
      rm -f "$out" "$res"
      pass "$2"
  else
      echo "$diff" > "$1.diff"
      fail "$2"
      exit 2
  fi
}

run_l_date () {
  echo "select strftime('$2', '$3', 'islocal');" | $SKDB >> "$1.out";
  date -d "$3"  +"$2" >> "$1.res";
}

run_date () {
  echo "select strftime('$2', '$3');" | $SKDB >> "$1.out";
  date -u -d "$3" +"$2" >> "$1.res";
}

run_date_test () {
  local base prefix diff
  base=$(basename "$1")
  prefix="$DATE_TMP_DIR/$base"
  rm -f "$prefix.out" "$prefix.res"
  run_date "$prefix" "A: %A" "$3"
  run_date "$prefix" "a: %a" "$3"
  run_date "$prefix" "B: %B" "$3"
  run_date "$prefix" "b: %b" "$3"
  run_date "$prefix" "C: %C" "$3"
  run_date "$prefix" "D: %D" "$3"
  run_date "$prefix" "d: %d" "$3"
  run_date "$prefix" "e: %e" "$3"
  run_date "$prefix" "F: %F" "$3"
  run_date "$prefix" "H: %H" "$3"
  run_date "$prefix" "h: %h" "$3"
  run_date "$prefix" "I: %I" "$3"
  run_date "$prefix" "j: %j" "$3"
  run_date "$prefix" "k: %k" "$3"
  run_date "$prefix" "L: %L" "$3"
  run_date "$prefix" "l: %l" "$3"
  run_date "$prefix" "M: %M" "$3"
  run_date "$prefix" "m: %m" "$3"
  run_date "$prefix" "n: line1%nn: line2" "$3"
  run_date "$prefix" "P: %P" "$3"
  run_date "$prefix" "p: %p" "$3"
  run_date "$prefix" "Q: %Q" "$3"
  run_date "$prefix" "R: %R" "$3"
  run_date "$prefix" "S: %S" "$3"
  run_date "$prefix" "T: %T" "$3"
  run_date "$prefix" "t: a%tb" "$3"
  run_date "$prefix" "U: %U" "$3"
  run_date "$prefix" "u: %u" "$3"
  run_date "$prefix" "V: %V" "$3"
  run_date "$prefix" "W: %W" "$3"
  run_date "$prefix" "w: %w" "$3"
  run_date "$prefix" "Y: %Y" "$3"
  run_date "$prefix" "y: %y" "$3"
  run_l_date "$prefix" "z: %z" "$3"
  run_l_date "$prefix" "Z: %Z" "$3"
  diff=$(diff -u "$prefix.out" "$prefix.res")
  if [ "$diff" == "" ]; then
      rm -f "$prefix.out" "$prefix.res"
      pass "$2"
  else
      echo "$diff" > "$1.diff"
      fail "$2"
      exit 2
  fi
}

##############################################################################
# testing modifiers with hours #
##############################################################################

run_hour_single () {
    local mod="$1"
    local hour="$2"
    local tmp suffix file
    tmp=${mod/+/plus}
    tmp=${tmp/-/minus}
    suffix=${tmp// /_}_${hour//:/_}
    file="test/dates/hour_$suffix.sql"
    if [ ! -f "$file" ]; then
      while IFS="" read -r d || [ -n "$d" ]
      do
        echo "select strftime('%Y-%m-%d %H:%M:%S', '$d $hour', '$mod');"
      done < "test/dates/valid_date_list2.txt" > "$file"
    fi
    run_test "$file" "$mod (at hour $hour)"
}

##############################################################################
# modify time #
##############################################################################

run_modify_time () {
  local date
  date=$(date +"%Y-%m-%d %H:%M:%S")
  if [ ! -f "test/dates/$1.sql" ]; then
    for i in {1..20500}; do
      echo "select strftime('%Y-%m-%d %H:%M:%S', '$date',  '$2$i $3');"
    done > "test/dates/$1.sql"
  fi
  run_test "test/dates/$1.sql" "$1"
}

##############################################################################
# testing epoch #
##############################################################################

run_epoch_utc_test () {
  local base out res diff
  base=$(basename "$1")
  out="$DATE_TMP_DIR/$base.out"
  res="$DATE_TMP_DIR/$base.res"
  sed "s/.*/select strftime('%Y-%m-%d %H:%M:%S => %s', '&');/" "test/dates/valid_date_list2.txt" | $SKDB > "$out"
  date -u -f "test/dates/valid_date_list2.txt" +"%Y-%m-%d %H:%M:%S => %s" > "$res"

  diff=$(diff -u "$out" "$res")
  if [ "$diff" == "" ]; then
      rm -f "$out" "$res"
      pass "$2"
  else
      echo "$diff" > "$1.diff"
      fail "$2"
      exit 2
  fi
}

run_epoch_locale_test () {
  local base out res diff
  base=$(basename "$1")
  out="$DATE_TMP_DIR/$base.out"
  res="$DATE_TMP_DIR/$base.res"
  sed "s/.*/select strftime('%Y-%m-%d %H:%M:%S => %s', '&', 'islocal');/" "test/dates/valid_date_list2.txt" | $SKDB > "$out"
  date -f "test/dates/valid_date_list2.txt" +"%Y-%m-%d %H:%M:%S => %s" > "$res"

  diff=$(diff -u "$out" "$res")
  if [ "$diff" == "" ]; then
      rm -f "$out" "$res"
      pass "$2"
  else
      echo "$diff" > "$1.diff"
      fail "$2"
      exit 2
  fi
}

run_date_job () {
  local kind="$1"
  shift
  case "$kind" in
    test) run_test "$1" "$2" ;;
    modify) run_modify_time "$1" "$2" "$3" ;;
    date) run_date_test "$1" "$2" "$3" ;;
    epoch_utc) run_epoch_utc_test "$1" "$2" ;;
    epoch_locale) run_epoch_locale_test "$1" "$2" ;;
    hour) run_hour_single "$1" "$2" ;;
  esac
}

# Make functions defined in this file visible to parallel's sub-shells
export -f pass fail run_date run_l_date run_hour_single run_date_test run_test run_modify_time run_epoch_utc_test run_epoch_locale_test run_date_job

DATE_PARALLEL_ARGS=(--colsep '\t')
if [ -n "${SKDB_DATE_JOBS:-}" ]; then
    DATE_PARALLEL_ARGS+=(--jobs "$SKDB_DATE_JOBS")
fi

# Run all date tests in a single GNU parallel pool, starting with the largest
# SQL files (LPT scheduling) so no barrier or long tail leaves cores idle.
{
    printf 'test\t%s\t%s\n' "test/dates/days.sql" "days"
    printf 'modify\t%s\t%s\t%s\n' \
        "add_minutes" "+" "minute" \
        "minus_minute" "-" "minute" \
        "add_hours" "+" "hour" \
        "minus_hours" "-" "hour"
    printf 'test\t%s\t%s\n' \
        "test/dates/plus_one_day.sql" "+1 day (at hour 00:00)" \
        "test/dates/minus_one_day.sql" "-1 day (at hour 00:00)" \
        "test/dates/weeknumbers.sql" "weeknumbers"
    printf 'epoch_utc\t%s\t%s\n' "test/dates/epoch_utc.sql" "epoch_utc"
    printf 'epoch_locale\t%s\t%s\n' "test/dates/epoch_locale.sql" "epoch_locale"
    printf 'date\t%s\t%s\t%s\n' \
        "test/dates/formats_1.sql" "formats 1" "2023-09-18 13:26:54" \
        "test/dates/formats_2.sql" "formats 2" "2021-01-27 08:52:03" \
        "test/dates/formats_3.sql" "formats 3" "1985-01-01 00:00:00" \
        "test/dates/formats_4.sql" "formats 4" "1963-12-31 00:00:00"
    for mod in "-365 day" "-366 day"; do
        for hour in "23:00" "23:30" "00:00" "00:30" "01:00"; do
            printf 'hour\t%s\t%s\n' "$mod" "$hour"
        done
    done
    for n in $(seq 0 6); do
        for hour in "23:00" "23:30" "00:00" "00:30" "01:00"; do
            printf 'hour\tweekday %s\t%s\n' "$n" "$hour"
        done
    done
    for n in $(seq 0 13); do
        for hour in "23:00" "23:30" "00:00" "00:30" "01:00"; do
            printf 'hour\t+%s month\t%s\n' "$n" "$hour"
            printf 'hour\t-%s month\t%s\n' "$n" "$hour"
        done
    done
    for n in $(seq 0 32); do
        for hour in "23:00" "23:30" "00:00" "00:30" "01:00"; do
            printf 'hour\t+%s day\t%s\n' "$n" "$hour"
            printf 'hour\t-%s day\t%s\n' "$n" "$hour"
        done
    done
} | parallel "${DATE_PARALLEL_ARGS[@]}" run_date_job
