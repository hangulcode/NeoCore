// 11칸을 세 번 순회한다. 회전 후 이전 값은 8, 처음과 마지막은 9와 7이다.
import vm_cases;

int failures = 0;
void Check(string name, int actual, int expected)
{
    if (actual != expected)
    {
        print("FAIL|" .. name .. "|" .. string(actual) .. "|" .. string(expected));
        failures++;
    }
}

Check("vec3_array_rw", vm_cases.Rotate3(11, 3), 798);
Check("vec4_array_rw", vm_cases.Rotate4(11, 3), 798);
Check("vec3_foreach", vm_cases.WideSum(11, 3), 66);
Check("list_copy", vm_cases.ListRead(11, 3), 15);
Check("list_foreach", vm_cases.ListSum(11, 3), 15);
Check("map_copy", vm_cases.MapRead(11, 3), 15);
Check("map_string", vm_cases.MapStrings(11, 3), 6);
Check("map_foreach", vm_cases.MapSum(11, 3), 15);
Check("array_foreach", vm_cases.IntSum(11, 3), -39);
Check("float_foreach", vm_cases.FloatSum(11, 3), -39);
Check("array32_foreach", vm_cases.Int32Sum(11, 3), -39);
Check("float32_foreach", vm_cases.Float32Sum(11, 3), -39);
Check("bool_foreach", vm_cases.BitCount(11, 3), 9);
if (failures == 0) print("vm checks ok");
