// VM 전용 측정. bench_vm_check.nc에서 같은 함수를 작은 입력으로 먼저 검산한다.
import system;
import vm_cases;

int REPS = 5;

void Measure(string name, fn(int,int)->int run, int passes)
{
    run(33, 2);
    float best = 1000000.0;
    int chk = 0;
    for (int r in 0, REPS, 1)
    {
        float start = system.clock();
        chk = run(8195, passes);
        float elapsed = system.clock() - start;
        if (elapsed < best) best = elapsed;
    }
    print(name .. "|" .. string(int(best * 1000000.0)) .. "|" .. string(chk));
}

Measure("vec3_array_rw", vm_cases.Rotate3, 256);
Measure("vec4_array_rw", vm_cases.Rotate4, 256);
Measure("vec3_foreach", vm_cases.WideSum, 384);
Measure("list_copy", vm_cases.ListRead, 192);
Measure("list_foreach", vm_cases.ListSum, 256);
Measure("map_copy", vm_cases.MapRead, 128);
Measure("map_string", vm_cases.MapStrings, 128);
Measure("map_foreach", vm_cases.MapSum, 192);
Measure("array_foreach", vm_cases.IntSum, 512);
Measure("float_foreach", vm_cases.FloatSum, 512);
Measure("array32_foreach", vm_cases.Int32Sum, 512);
Measure("float32_foreach", vm_cases.Float32Sum, 512);
Measure("bool_foreach", vm_cases.BitCount, 384);
