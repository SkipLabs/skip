set pagination off
set confirm off
set width 0
break debug_locals.sk:17
run
info args
info locals
print *items
print *obj
print total + base
print pair
bt 2
