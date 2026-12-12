import system;

// 저장 데이터에서 쓰는 값은 나중에 항목 순서가 바뀌어도 유지되도록 명시한다.
public enum ShipState
{
    Idle = 0,
    Moving = 1,
    Mining = 10,
};

struct Ship
{
    ShipState state = ShipState.Idle;
    list<ShipState> history;
};

string Describe(ShipState state)
{
    switch (state)
    {
    case ShipState.Idle, ShipState.Moving:
        return "Waiting or moving";
    case ShipState.Mining:
        return "Mining";
    case ShipState(999):
        return "Reserved";
    default:
        return "Unknown code " .. int(state);
    }
}

// 아직 이름이 없는 값도 정수로 저장하고 복원한다.
Ship ship = Ship(ShipState.Mining, [ShipState.Idle, ShipState(999)]);
string saved = system.jsonEncode(ship);
Ship restored = system.jsonDecode<Ship>(saved);

print("Current state = " .. restored.state);
print(saved);
print(Describe(restored.history[1]));

export bool CheckPassed()
{
    return restored.state == ShipState.Mining && string(restored.state) == "Mining"
        && int(restored.history[1]) == 999 && Describe(restored.history[1]) == "Reserved"
        && Describe(ShipState(-1)) == "Unknown code -1";
}
