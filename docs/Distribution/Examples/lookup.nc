map<string, int> score = {};
score["player"] = 42;
int value = -1;
if (score.try_get("player", out value)) print(value);
if (!score.try_get("guest", out value)) print(value);
