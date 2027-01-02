import math;

float Distance(float x, float y)
{
    return math.sqrt(x*x + y*y);
}

float Step(float x, float speed, float dt)
{
    return math.Clamp(x + speed*dt, 0.0, 1.0);
}

print(Distance(3.0, 4.0));
print(Step(0.75, 2.0, 0.25));
print(math.IsNaN(math.fmod(5.0, 0.0)) ? 1 : 0);
