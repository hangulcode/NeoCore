struct Unit { int hp; float x; };
void Damage(list<Unit> units) { units[0].hp -= 3; }

int PreviousHealth(list<Unit> units)
{
    Unit before = units[0];
    Damage(units);
    return before.hp;
}

list<Unit> units = [Unit(10, 4.0)];
print(PreviousHealth(units));
print(units[0].hp);
