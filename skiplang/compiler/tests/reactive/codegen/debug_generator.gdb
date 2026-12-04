set pagination off
set confirm off
set width 0
break debug_generator.sk:7
run
info locals
continue
info locals
print total
print i
print n
print label
