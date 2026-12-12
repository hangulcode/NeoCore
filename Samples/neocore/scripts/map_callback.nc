export void Update()
{
    Vector3 position = g_sData.Transform;
    position.x += 2.0;
    g_sData.Transform = position;
    print(string(position.x) .. "," .. string(position.y) .. "," .. string(position.z));
}
