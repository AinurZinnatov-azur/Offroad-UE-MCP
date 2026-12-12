// Coverage for the animation read handlers. Everything is built in memory by
// the fixture (SequencerTestFixture.h) from the engine's own SkeletalCube mesh
// and skeleton: a 10-frame AnimSequence with root bone keys and one float curve
// "TestCurve" with two keys. Nothing is saved, and cleanup marks packages
// garbage with the dirty flag cleared. Helper names here are unique across the
// test suite: the module builds as a unity build and anonymous namespaces merge.

#if WITH_DEV_AUTOMATION_TESTS

#include "HandlerRegistry.h"
#include "Handlers/AnimationHandlers.h"
#include "Tests/SequencerTestFixture.h"
#include "Misc/AutomationTest.h"
#include "Animation/AnimSequence.h"
#include "Animation/Skeleton.h"

namespace
{
	// Run a handler and unwrap the object response, or nullptr when the
	// response is missing or not an object.
	TSharedPtr<FJsonObject> RunAnimationHandler(
		FMCPHandlerRegistry& Registry, const TCHAR* Method, const TSharedPtr<FJsonObject>& Request)
	{
		const TSharedPtr<FJsonValue> Response = Registry.ExecuteHandler(Method, Request);
		if (Response.IsValid() && Response->Type == EJson::Object)
		{
			return Response->AsObject();
		}
		return nullptr;
	}

	TSharedPtr<FJsonObject> MakeAssetRequest(const FString& AssetPath)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("assetPath"), AssetPath);
		return Request;
	}
}

// The base read test: on the fixture, get_sequence_info reports the frame
// count, get_sequence_curves lists TestCurve, get_curve_keys returns its two
// keys, list_bone_tracks carries the root bone, get_bone_track_keys over the
// 0..1 window returns at most two keys, and get_skeleton_info reports a
// SkeletalCube bone count above zero.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FAnimationReadTest,
	"UE.MCP.Animation.Read",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FAnimationReadTest::RunTest(const FString& Parameters)
{
	constexpr int32 NumFrames = 10;
	UAnimSequence* Anim = UEMCPTest::CreateTestAnimSequence(TEXT("Anim_Read"), NumFrames);
	TestNotNull(TEXT("test anim sequence created"), Anim);
	if (!Anim)
	{
		return true;
	}
	// The skeleton the fixture bound, for the root bone name and the
	// get_skeleton_info call.
	USkeleton* Skeleton = Anim->GetSkeleton();
	TestNotNull(TEXT("fixture bound a skeleton"), Skeleton);
	const FString AnimPath = Anim->GetPathName();

	FMCPHandlerRegistry Registry;
	FAnimationHandlers::RegisterHandlers(Registry);

	// get_sequence_info (bridge: get_anim_sequence_info): numFrames is the
	// fixture's frame count.
	{
		const TSharedPtr<FJsonObject> Info = RunAnimationHandler(
			Registry, TEXT("get_anim_sequence_info"), MakeAssetRequest(AnimPath));
		TestTrue(TEXT("get_anim_sequence_info returns an object"), Info.IsValid());
		if (Info.IsValid())
		{
			bool bSuccess = false;
			Info->TryGetBoolField(TEXT("success"), bSuccess);
			TestTrue(TEXT("get_anim_sequence_info succeeds"), bSuccess);
			double NumFramesOut = -1;
			Info->TryGetNumberField(TEXT("numFrames"), NumFramesOut);
			TestEqual(
				TEXT("numFrames matches the fixture"),
				static_cast<int32>(NumFramesOut), NumFrames);
		}
	}

	// get_sequence_curves: TestCurve is listed as a float curve.
	{
		const TSharedPtr<FJsonObject> Curves = RunAnimationHandler(
			Registry, TEXT("get_sequence_curves"), MakeAssetRequest(AnimPath));
		TestTrue(TEXT("get_sequence_curves returns an object"), Curves.IsValid());
		if (Curves.IsValid())
		{
			bool bSuccess = false;
			Curves->TryGetBoolField(TEXT("success"), bSuccess);
			TestTrue(TEXT("get_sequence_curves succeeds"), bSuccess);
			const TArray<TSharedPtr<FJsonValue>>* CurveList = nullptr;
			TestTrue(
				TEXT("response carries a curves array"),
				Curves->TryGetArrayField(TEXT("curves"), CurveList));
			bool bFoundTestCurve = false;
			if (CurveList)
			{
				for (const TSharedPtr<FJsonValue>& Item : *CurveList)
				{
					const TSharedPtr<FJsonObject>* Entry = nullptr;
					if (!Item->TryGetObject(Entry) || !Entry->IsValid())
					{
						continue;
					}
					FString Name;
					if ((*Entry)->TryGetStringField(TEXT("name"), Name) && Name == TEXT("TestCurve"))
					{
						bFoundTestCurve = true;
						FString Type;
						(*Entry)->TryGetStringField(TEXT("type"), Type);
						TestEqual(TEXT("TestCurve is a float curve"), Type, FString(TEXT("Float")));
					}
				}
			}
			TestTrue(TEXT("get_sequence_curves lists TestCurve"), bFoundTestCurve);
		}
	}

	// get_curve_keys: the curve's two keys.
	{
		TSharedPtr<FJsonObject> Request = MakeAssetRequest(AnimPath);
		Request->SetStringField(TEXT("curveName"), TEXT("TestCurve"));
		const TSharedPtr<FJsonObject> Keys = RunAnimationHandler(
			Registry, TEXT("get_curve_keys"), Request);
		TestTrue(TEXT("get_curve_keys returns an object"), Keys.IsValid());
		if (Keys.IsValid())
		{
			bool bSuccess = false;
			Keys->TryGetBoolField(TEXT("success"), bSuccess);
			TestTrue(TEXT("get_curve_keys succeeds"), bSuccess);
			const TArray<TSharedPtr<FJsonValue>>* KeyList = nullptr;
			TestTrue(
				TEXT("response carries a keys array"),
				Keys->TryGetArrayField(TEXT("keys"), KeyList));
			TestEqual(TEXT("TestCurve has two keys"), KeyList ? KeyList->Num() : -1, 2);
			double NumKeys = -1;
			Keys->TryGetNumberField(TEXT("numKeys"), NumKeys);
			TestEqual(TEXT("numKeys matches the key list"), static_cast<int32>(NumKeys), 2);
		}
	}

	// list_bone_tracks: the fixture keyed the root bone.
	const FString RootBoneName =
		Skeleton ? Skeleton->GetReferenceSkeleton().GetBoneName(0).ToString() : FString();
	TestFalse(TEXT("the skeleton has a root bone"), RootBoneName.IsEmpty());
	{
		const TSharedPtr<FJsonObject> Tracks = RunAnimationHandler(
			Registry, TEXT("list_bone_tracks"), MakeAssetRequest(AnimPath));
		TestTrue(TEXT("list_bone_tracks returns an object"), Tracks.IsValid());
		if (Tracks.IsValid())
		{
			bool bSuccess = false;
			Tracks->TryGetBoolField(TEXT("success"), bSuccess);
			TestTrue(TEXT("list_bone_tracks succeeds"), bSuccess);
			const TArray<TSharedPtr<FJsonValue>>* NameList = nullptr;
			TestTrue(
				TEXT("response carries a boneNames array"),
				Tracks->TryGetArrayField(TEXT("boneNames"), NameList));
			bool bFoundRoot = false;
			if (NameList)
			{
				for (const TSharedPtr<FJsonValue>& Item : *NameList)
				{
					FString Name;
					if (Item->TryGetString(Name) && Name == RootBoneName)
					{
						bFoundRoot = true;
						break;
					}
				}
			}
			TestTrue(TEXT("list_bone_tracks carries the root bone"), bFoundRoot);
		}
	}

	// get_bone_track_keys over the 0..1 window: at most two keys (the window
	// is inclusive; the fixture's track is dense, one transform per frame).
	{
		TSharedPtr<FJsonObject> Request = MakeAssetRequest(AnimPath);
		Request->SetStringField(TEXT("boneName"), RootBoneName);
		Request->SetNumberField(TEXT("pageSize"), 3);
		const auto Page = RunAnimationHandler(Registry, TEXT("get_bone_track_keys"), Request);
		double Next = 0;
		TestTrue(TEXT("bone page has a resume frame"), Page && Page->TryGetNumberField(TEXT("nextFrame"), Next) && Next == 3);
		for (int32 Start = 3; Start <= NumFrames; Start += 3)
		{
			Request->SetNumberField(TEXT("startFrame"), Next);
			const auto More = RunAnimationHandler(Registry, TEXT("get_bone_track_keys"), Request);
			const int32 End = FMath::Min(Start + 2, NumFrames);
			TestTrue(TEXT("pages are contiguous and terminate"), More &&
				More->GetNumberField(TEXT("startFrame")) == Start && More->GetNumberField(TEXT("endFrame")) == End &&
				(End == NumFrames ? !More->HasField(TEXT("nextFrame")) :
					More->TryGetNumberField(TEXT("nextFrame"), Next) && Next == End + 1));
		}
		Request->SetNumberField(TEXT("startFrame"), 0);
		Request->SetNumberField(TEXT("endFrame"), 1);
		const TSharedPtr<FJsonObject> TrackKeys = RunAnimationHandler(
			Registry, TEXT("get_bone_track_keys"), Request);
		TestTrue(TEXT("get_bone_track_keys returns an object"), TrackKeys.IsValid());
		if (TrackKeys.IsValid())
		{
			bool bSuccess = false;
			TrackKeys->TryGetBoolField(TEXT("success"), bSuccess);
			TestTrue(TEXT("get_bone_track_keys succeeds"), bSuccess);
			const TArray<TSharedPtr<FJsonValue>>* Positions = nullptr;
			TestTrue(
				TEXT("response carries a positions array"),
				TrackKeys->TryGetArrayField(TEXT("positions"), Positions));
			TestTrue(
				TEXT("the 0..1 window returns at most two keys"),
				Positions && Positions->Num() <= 2);
		}
	}

	// get_skeleton_info: the SkeletalCube bone count is above zero.
	if (Skeleton)
	{
		const TSharedPtr<FJsonObject> SkeletonInfo = RunAnimationHandler(
			Registry, TEXT("get_skeleton_info"), MakeAssetRequest(Skeleton->GetPathName()));
		TestTrue(TEXT("get_skeleton_info returns an object"), SkeletonInfo.IsValid());
		if (SkeletonInfo.IsValid())
		{
			bool bSuccess = false;
			SkeletonInfo->TryGetBoolField(TEXT("success"), bSuccess);
			TestTrue(TEXT("get_skeleton_info succeeds"), bSuccess);
			double BoneCount = -1;
			SkeletonInfo->TryGetNumberField(TEXT("boneCount"), BoneCount);
			TestTrue(TEXT("SkeletalCube has bones"), BoneCount > 0.0);
		}
	}

	UEMCPTest::CleanupTestObjects({ Anim });
	return true;
}

#endif