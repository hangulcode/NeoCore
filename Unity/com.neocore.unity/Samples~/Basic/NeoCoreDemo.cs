using System;
using NeoCore.Unity;
using UnityEngine;

public sealed class NeoCoreDemo : MonoBehaviour
{
    public TextAsset Script;
    private NeoCore.Unity.Program program;
    private Instance instance;

    private void OnEnable()
    {
        Boot();
    }

    private void Boot()
    {
        Teardown();
        try
        {
            if (Script == null) throw new InvalidOperationException("Assign the imported demo.nc asset to Script");
            program = NeoCore.Unity.Program.Compile(Script.text, Script.name + ".nc");
            // 이 데모는 프로그램 하나가 VM 하나를 소유한다. VM을 공유한다면
            // 설정과 프레임별 호출도 중앙 호스트에서 한 번만 수행한다.
            program.SetCollectionBudget(1024);
            program.SetDeferredDestruction(true);
            program.SetTrimPagesPerCall(4);
            instance = program.CreateInstance();
            instance.Run().RequireCompleted();
            Debug.Log("[neocore] " + name + " is now driven by demo.nc");
        }
        catch (Exception error)
        {
            Debug.LogError("[neocore] " + error.Message);
            Teardown();
            enabled = false;
        }
    }

    public void Step(double deltaTime, double time)
    {
        if (instance == null || !instance.IsAlive)
        {
            Boot();
            if (instance == null) return;
        }
        bool firstTick = instance.Call("Update", Scalar.Float(deltaTime), Scalar.Float(time)).RequireCompleted().AsBool();
        transform.localPosition = new Vector3(
            (float)instance.Call("PositionX").RequireCompleted().AsFloat(),
            (float)instance.Call("PositionY").RequireCompleted().AsFloat(),
            (float)instance.Call("PositionZ").RequireCompleted().AsFloat());
        // while로 끝까지 비우면 한 프레임에 비용이 몰린다. 남은 작업은 다음 Step으로 넘긴다.
        program.CollectGarbage();
        if (firstTick) Debug.Log("[neocore] typed NeoCore script is driving this transform");
    }

    private void Update()
    {
        try { Step(Time.deltaTime, Time.time); }
        catch (Exception error)
        {
            Debug.LogError("[neocore] Update failed: " + error.Message);
            enabled = false;
        }
    }

    private void OnDisable() { Teardown(); }
    private void OnDestroy() { Teardown(); }
    private void Teardown()
    {
        if (instance != null) instance.Dispose();
        instance = null;
        // OnDisable에 이어 OnDestroy가 호출돼도 같은 핸들을 두 번 정리하지 않는다.
        var owner = program;
        program = null;
        if (owner == null || !owner.IsAlive) return;
        try
        {
            owner.CollectGarbage(true);
        }
        finally
        {
            // 네이티브 회수 실패는 호출자에게 전달하되 프로그램은 반드시 반환한다.
            owner.Dispose();
        }
    }
}
