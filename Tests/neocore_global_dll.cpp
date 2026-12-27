#include <cstring>

extern "C" __declspec(dllimport) void RunDllPool(bool start, bool release);

int main(int argc, char** argv)
{
    if (argc != 2) return 1;
    if (std::strcmp(argv[1], "idle") == 0) RunDllPool(false, false);
    else if (std::strcmp(argv[1], "release") == 0) RunDllPool(true, true);
    else if (std::strcmp(argv[1], "active") == 0) RunDllPool(true, false);
    else return 1;
    return 0;
}
