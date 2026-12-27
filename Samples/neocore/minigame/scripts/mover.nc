float speed = 1.0;
int updates = 0;
int events = 0;
int wakeups = 0;
Vector3 origin = this.Position;

void OnUpdate(float dt)
{
    Mover mover = this as Mover;
    if (mover == null) { return; }
    updates += 1;
    mover.MoveX(speed * dt);
}

void OnEvent(int strength)
{
    events += 1;
    speed = float(strength);
    Services.Record(this.Id, "event");
}

void DelayedEvent()
{
    GameObject saved = this;
    // 0도 실행을 양보한다. 저장한 ID는 재개 후 멤버에 접근할 때 다시 검증한다.
    sleep(0);
    saved.Position.y += 1.0;
    wakeups += 1;
    Services.Record(saved.Id, "awake");
}

export int UpdateCount() { return updates; }
export int EventCount() { return events; }
export int WakeCount() { return wakeups; }
export float OriginX() { return origin.x; }

export bool IsMover(GameObject candidate) { return candidate is Mover; }

export int MoverId(GameObject candidate)
{
    Mover mover = candidate as Mover;
    return mover == null ? 0 : mover.Id;
}

export void SubscribeTo(GameObject receiver) { receiver.AddEvent("OnEvent", OnEvent); }

this.AddEvent("OnUpdate", OnUpdate);
this.AddEvent("OnEvent", OnEvent);
this.AddEvent("DelayedEvent", DelayedEvent);
