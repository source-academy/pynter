x = 10
s = "ab" + "cd"
xs = [1, 2]
ys = xs
def make():
    n = 0
    def inc():
        nonlocal n
        n = n + 1
        return n
    return inc
count = make()
def get_x():
    return x
print(x, s, count())
