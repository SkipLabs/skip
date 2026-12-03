set pagination off
set confirm off
set width 0
break 'sk.probe'
run
info args
print p
print s
print *arr
print *obj
print obj->x + 1
bt 2
