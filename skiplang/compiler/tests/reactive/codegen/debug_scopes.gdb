set pagination off
set confirm off
set width 0
break debug_scopes.sk:5
break debug_scopes.sk:9
run
info locals
print x
continue
info locals
print x
