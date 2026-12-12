export void Time9(int n)
{
    for (int i in 1, 10)
        print(string(n) .. " x " .. string(i) .. " = " .. string(n * i));
}

for (int n in 1, 10) Time9(n);
