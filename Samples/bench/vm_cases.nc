// 측정과 작은 입력 검산이 같은 코드를 실행한다. 부동소수점 입력은 이진수로 정확히 표현된다.
public int IntSum(int n, int passes)
{
    array<int> a = array<int>(n);
    for (int i in 0, n, 1) a[i] = (i & 7) - 4;
    int sum = 0;
    for (int r in 0, passes, 1)
        foreach (int v in a) sum += v;
    return sum;
}

public int FloatSum(int n, int passes)
{
    array<float> a = array<float>(n);
    for (int i in 0, n, 1) a[i] = ((i & 7) - 4) * 0.25;
    float sum = 0.0;
    for (int r in 0, passes, 1)
        foreach (float v in a) sum += v;
    return int(sum * 4.0);
}

public int Int32Sum(int n, int passes)
{
    array32<int> a = array32<int>(n);
    for (int i in 0, n, 1) a[i] = (i & 7) - 4;
    int sum = 0;
    for (int r in 0, passes, 1)
        foreach (int v in a) sum += v;
    return sum;
}

public int Float32Sum(int n, int passes)
{
    array32<float> a = array32<float>(n);
    for (int i in 0, n, 1) a[i] = ((i & 7) - 4) * 0.25;
    float sum = 0.0;
    for (int r in 0, passes, 1)
        foreach (float v in a) sum += v;
    return int(sum * 4.0);
}

public int BitCount(int n, int passes)
{
    array<bool> a = array<bool>(n);
    for (int i in 0, n, 1) a[i] = (i & 3) == 0;
    int sum = 0;
    for (int r in 0, passes, 1)
        foreach (bool v in a) if (v) sum++;
    return sum;
}

// 한 바퀴마다 한 칸씩 회전한다. 벡터 생성이나 덧셈은 안쪽 루프에서 제외한다.
public int Rotate3(int n, int passes)
{
    array<Vector3> a = array<Vector3>(n);
    for (int i in 0, n, 1) a[i] = Vector3(0.0, 0.0, float(i));
    Vector3 prev = Vector3(0.0, 0.0, -1.0);
    for (int r in 0, passes, 1)
    {
        for (int i in 0, n, 1)
        {
            Vector3 v = a[i];
            a[i] = prev;
            prev = v;
        }
    }
    return int(prev.z + a[0].z * 10.0 + a[n - 1].z * 100.0);
}

public int Rotate4(int n, int passes)
{
    array<Vector4> a = array<Vector4>(n);
    for (int i in 0, n, 1) a[i] = Vector4(0.0, 0.0, 0.0, float(i));
    Vector4 prev = Vector4(0.0, 0.0, 0.0, -1.0);
    for (int r in 0, passes, 1)
    {
        for (int i in 0, n, 1)
        {
            Vector4 v = a[i];
            a[i] = prev;
            prev = v;
        }
    }
    return int(prev.w + a[0].w * 10.0 + a[n - 1].w * 100.0);
}

public int WideSum(int n, int passes)
{
    array<Vector3> a = array<Vector3>(n, Vector3(0.0, 0.0, 2.0));
    float sum = 0.0;
    for (int r in 0, passes, 1)
        foreach (Vector3 v in a) sum += v.z;
    return int(sum);
}

public int ListRead(int n, int passes)
{
    list<Vector3> a = [];
    a.resize(n);
    for (int i in 0, n, 1) a[i] = Vector3(0.0, 0.0, float(i & 1));
    float sum = 0.0;
    for (int r in 0, passes, 1)
        for (int i in 0, n, 1)
        {
            Vector3 v = a[i];
            sum += v.z;
        }
    return int(sum);
}

public int ListSum(int n, int passes)
{
    list<Vector3> a = [];
    a.resize(n);
    for (int i in 0, n, 1) a[i] = Vector3(0.0, 0.0, float(i & 1));
    float sum = 0.0;
    for (int r in 0, passes, 1)
        foreach (Vector3 v in a) sum += v.z;
    return int(sum);
}

public int MapRead(int n, int passes)
{
    map<int,Vector4> m = {};
    for (int i in 0, n, 1) m[i] = Vector4(0.0, 0.0, 0.0, float(i & 1));
    float sum = 0.0;
    for (int r in 0, passes, 1)
        for (int i in 0, n, 1)
        {
            Vector4 v = m[i];
            sum += v.w;
        }
    return int(sum);
}

public int MapStrings(int n, int passes)
{
    map<int,string> m = {0:"ab", 1:"xyz"};
    int sum = 0;
    string v;
    for (int r in 0, passes, 1)
    {
        for (int i in 0, n, 1) v = m[i & 1];
        sum += v.len();
    }
    return sum;
}

public int MapSum(int n, int passes)
{
    map<int,Vector3> m = {};
    for (int i in 0, n, 1) m[i] = Vector3(0.0, 0.0, float(i & 1));
    float sum = 0.0;
    for (int r in 0, passes, 1)
        foreach (int k, Vector3 v in m) sum += v.z;
    return int(sum);
}
