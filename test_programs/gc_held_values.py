# Values that only the VM's C code refers to while it allocates. Run with PYNTER_GC_STRESS, which
# collects at every allocation.
s = "abc" + "def"
print(str(1) + str(2))
print(s[2] + s[3])
print([s, s] * 2)
z = 1j
print((z + 1j) * (z + 2j))
xs = llist("a" + "b", "c" + "d", "e" + "f")
print(head(xs) + head(tail(xs)) + head(tail(tail(xs))))
