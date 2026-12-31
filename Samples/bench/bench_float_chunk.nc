import system;
array<float> cells = array<float>(32768);
for (int j in 0, 32768) cells[j] = (j & 7) * 0.25;
int FloatChunk(int n)
{
    float sum = 0.0;
    for (int i in 0, n)
    {
        float x = cells[i];
        sum += ((x * 1.5 + 0.25) * x - 0.5) * 2.0;
    }
    return int(sum);
}

for (int warm in 0, 20) FloatChunk(32768);
float best = 1000000.0;
int checksum = 0;
for (int r in 0, 5)
{
    int total = 0;
    float start = system.clock();
    for (int k in 0, 100) total += FloatChunk(32768);
    float elapsed = system.clock() - start;
    if (elapsed < best) best = elapsed;
    checksum = total;
}
print("float100|" .. string(int(best * 1000000.0)) .. "|" .. string(checksum));
