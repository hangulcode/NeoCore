import system;
array<int> cells = array<int>(32768);
int FillChunk(int n)
{
    int sum = 0;
    for (int i in 0, n)
    {
        cells[i] = (i * 31 + 17) & 255;
        sum += cells[i];
    }
    return sum;
}

for (int warm in 0, 20) FillChunk(32768);
float best = 1000000.0;
int checksum = 0;
for (int r in 0, 5)
{
    int total = 0;
    float start = system.clock();
    for (int k in 0, 100) total += FillChunk(32768);
    float elapsed = system.clock() - start;
    if (elapsed < best) best = elapsed;
    checksum = total;
}
print("chunk100|" .. string(int(best * 1000000.0)) .. "|" .. string(checksum));
