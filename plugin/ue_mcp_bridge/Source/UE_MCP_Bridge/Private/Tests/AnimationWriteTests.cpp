// Coverage for the animation write handlers. Everything is built in memory
// by the fixture
// (SequencerTestFixture.h) from the engine's own SkeletalCube mesh and
// skeleton: 30-frame AnimSequences (1.0 second at 30 fps) with a dense root
// bone track and one float curve "TestCurve". Only the unattended round trip
// saves a copy under Saved/Automation. Cleanup
// marks packages garbage with the dirty flag cleared.
// Helper names here are unique across the test suite: the module builds as a
// unity build and anonymous namespaces merge.
//
// Five scenarios:
//   1. add_notify -> get_sequence_notifies carries it; remove_notify -> gone.
//   2. add_curve (Float) -> remove_curve -> gone from the read-back.
//   3. set_curve_keys with three keys -> get_curve_keys returns them.
//   4. set_bone_track_keys with a constant key [0,0,10] ->
//      GetBoneTransform at time 0 -> (0,0,10).
//   5. copy_bone_pose_between_sequences between two sequences on the same
//      (fixture) skeleton -> the dest carries the keys, the source is
//      unchanged.
// remove_curve is covered inside scenario 2 and the bone track of scenario 4
// is read back through get_bone_track_keys, both beyond the five scenarios above.

#if WITH_DEV_AUTOMATION_TESTS

#include "HandlerRegistry.h"
#include "Handlers/AnimationHandlers.h"
#include "Tests/SequencerTestFixture.h"
#include "Misc/AutomationTest.h"
#include "Animation/AnimSequence.h"
#include "Animation/Skeleton.h"
#include "BoneIndices.h"
#include "Editor/Transactor.h"
#include "Misc/PackageName.h"
#include "UObject/SavePackage.h"

namespace
{
	// Run a handler and unwrap the object response, or nullptr when the
	// response is missing or not an object.
	TSharedPtr<FJsonObject> RunAnimationWriteHandler(
		FMCPHandlerRegistry& Registry, const TCHAR* Method, const TSharedPtr<FJsonObject>& Request)
	{
		const TSharedPtr<FJsonValue> Response = Registry.ExecuteHandler(Method, Request);
		if (Response.IsValid() && Response->Type == EJson::Object)
		{
			return Response->AsObject();
		}
		return nullptr;
	}

	TSharedPtr<FJsonObject> MakeWriteAssetRequest(const FString& AssetPath)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("assetPath"), AssetPath);
		return Request;
	}

	// A [[x,y,z], ...] positions/scales array with one entry.
	TArray<TSharedPtr<FJsonValue>> MakeWriteVec3List(double X, double Y, double Z)
	{
		TArray<TSharedPtr<FJsonValue>> Inner = {
			MakeShared<FJsonValueNumber>(X),
			MakeShared<FJsonValueNumber>(Y),
			MakeShared<FJsonValueNumber>(Z),
		};
		return { MakeShared<FJsonValueArray>(Inner) };
	}

	// A [[x,y,z,w], ...] rotations array with one identity entry.
	TArray<TSharedPtr<FJsonValue>> MakeWriteIdentityQuatList()
	{
		TArray<TSharedPtr<FJsonValue>> Inner = {
			MakeShared<FJsonValueNumber>(0.0),
			MakeShared<FJsonValueNumber>(0.0),
			MakeShared<FJsonValueNumber>(0.0),
			MakeShared<FJsonValueNumber>(1.0),
		};
		return { MakeShared<FJsonValueArray>(Inner) };
	}

	bool MCPWriteTestGetBool(const TSharedPtr<FJsonObject>& Obj, const TCHAR* Field)
	{
		bool bValue = false;
		return Obj->TryGetBoolField(Field, bValue) && bValue;
	}

	double MCPWriteTestGetNumber(const TSharedPtr<FJsonObject>& Obj, const TCHAR* Field)
	{
		double Value = -1.0;
		Obj->TryGetNumberField(Field, Value);
		return Value;
	}

	FString MCPWriteTestGetString(const TSharedPtr<FJsonObject>& Obj, const TCHAR* Field)
	{
		FString Value;
		Obj->TryGetStringField(Field, Value);
		return Value;
	}

	// The merged read-back of a write response: the named array of the re-read
	// state, or nullptr when the response does not carry it.
	const TArray<TSharedPtr<FJsonValue>>* MCPWriteTestReadArray(
		const TSharedPtr<FJsonObject>& WriteResponse, const TCHAR* Field)
	{
		const TArray<TSharedPtr<FJsonValue>>* Arr = nullptr;
		if (WriteResponse.IsValid() && WriteResponse->TryGetArrayField(Field, Arr))
		{
			return Arr;
		}
		return nullptr;
	}
}

// The base test for the write handlers.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FAnimationWriteTest,
	"UE.MCP.Animation.Write",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FAnimationWriteTest::RunTest(const FString& Parameters)
{
	constexpr int32 NumFrames = 30;

	UAnimSequence* Anim = UEMCPTest::CreateTestAnimSequence(TEXT("Anim_Write"), NumFrames);
	UAnimSequence* BoneAnim = UEMCPTest::CreateTestAnimSequence(TEXT("Anim_Write_Bone"), NumFrames);
	UAnimSequence* SrcAnim = UEMCPTest::CreateTestAnimSequence(TEXT("Anim_Write_Src"), NumFrames);
	UAnimSequence* DstAnim = UEMCPTest::CreateTestAnimSequence(TEXT("Anim_Write_Dst"), NumFrames);
	TestTrue(
		TEXT("fixture anim sequences created"),
		Anim != nullptr && BoneAnim != nullptr && SrcAnim != nullptr && DstAnim != nullptr);
	if (!Anim || !BoneAnim || !SrcAnim || !DstAnim)
	{
		return true;
	}
	// The skeleton every fixture sequence carries, for the root bone name and
	// the transform checks.
	USkeleton* Skeleton = Anim->GetSkeleton();
	TestNotNull(TEXT("fixture bound a skeleton"), Skeleton);
	const FString AnimPath = Anim->GetPathName();
	const FString BoneAnimPath = BoneAnim->GetPathName();
	const FString SrcPath = SrcAnim->GetPathName();
	const FString DstPath = DstAnim->GetPathName();
	const FString RootBoneName = Skeleton
		? Skeleton->GetReferenceSkeleton().GetBoneName(0).ToString()
		: FString();
	TestFalse(TEXT("the skeleton has a root bone"), RootBoneName.IsEmpty());
	if (RootBoneName.IsEmpty())
	{
		return true;
	}
	const int32 RootBoneIdx = Skeleton
		? Skeleton->GetReferenceSkeleton().FindBoneIndex(FName(*RootBoneName))
		: INDEX_NONE;

	FMCPHandlerRegistry Registry;
	FAnimationHandlers::RegisterHandlers(Registry);

	// Scenario 1: add_notify, then remove_notify.
	{
		TSharedPtr<FJsonObject> Request = MakeWriteAssetRequest(AnimPath);
		Request->SetStringField(TEXT("notifyClass"), TEXT("AnimNotify_PlaySound"));
		Request->SetNumberField(TEXT("time"), 0.5);
		Request->SetStringField(TEXT("trackName"), TEXT("MyTrack"));
		const TSharedPtr<FJsonObject> Added = RunAnimationWriteHandler(
			Registry, TEXT("add_notify"), Request);
		TestTrue(TEXT("add_notify returns an object"), Added.IsValid());
		if (Added.IsValid())
		{
			TestTrue(TEXT("add_notify succeeds"), MCPWriteTestGetBool(Added, TEXT("success")));
			TestEqual(
				TEXT("add_notify reports the notify class"),
				MCPWriteTestGetString(Added, TEXT("notifyClass")), FString(TEXT("AnimNotify_PlaySound")));
			TestEqual(TEXT("add_notify reports index 0"), MCPWriteTestGetNumber(Added, TEXT("index")), 0.0);
			TestEqual(TEXT("add_notify reports the time"), MCPWriteTestGetNumber(Added, TEXT("time")), 0.5);
			// The re-read state: one notify, named after the class, at 0.5 s.
			TestEqual(
				TEXT("add_notify read-back carries one notify"),
				MCPWriteTestGetNumber(Added, TEXT("count")), 1.0);
			const TArray<TSharedPtr<FJsonValue>>* Notifies =
				MCPWriteTestReadArray(Added, TEXT("notifies"));
			TestTrue(TEXT("add_notify response carries the notifies array"), Notifies != nullptr);
			if (Notifies && Notifies->Num() == 1)
			{
				const TSharedPtr<FJsonObject>* Entry = nullptr;
				TestTrue(TEXT("the notify entry is an object"), (*Notifies)[0]->TryGetObject(Entry));
				if (Entry && Entry->IsValid())
				{
					// The event carries the engine's notify name: GetNotifyName()
					// strips the AnimNotify_ prefix, the way the engine's own
					// class-based add names the event.
					TestEqual(
						TEXT("the notify is named after the class"),
						MCPWriteTestGetString(*Entry, TEXT("name")), FString(TEXT("PlaySound")));
					TestEqual(
						TEXT("the notify sits at the requested time"),
						MCPWriteTestGetNumber(*Entry, TEXT("time")), 0.5);
					TestEqual(
						TEXT("the notify sits on the requested track"),
						MCPWriteTestGetString(*Entry, TEXT("trackName")), FString(TEXT("MyTrack")));
				}
			}
		}

		TSharedPtr<FJsonObject> RemoveRequest = MakeWriteAssetRequest(AnimPath);
		RemoveRequest->SetNumberField(TEXT("notifyIndex"), 0);
		const TSharedPtr<FJsonObject> Removed = RunAnimationWriteHandler(
			Registry, TEXT("remove_notify"), RemoveRequest);
		TestTrue(TEXT("remove_notify returns an object"), Removed.IsValid());
		if (Removed.IsValid())
		{
			TestTrue(TEXT("remove_notify succeeds"), MCPWriteTestGetBool(Removed, TEXT("success")));
			TestEqual(
				TEXT("remove_notify names the removed notify"),
				MCPWriteTestGetString(Removed, TEXT("removedName")), FString(TEXT("PlaySound")));
			TestEqual(
				TEXT("remove_notify reports the remaining count"),
				MCPWriteTestGetNumber(Removed, TEXT("remainingCount")), 0.0);
			// The re-read state: the notify list is empty again.
			TestEqual(
				TEXT("remove_notify read-back carries no notifies"),
				MCPWriteTestGetNumber(Removed, TEXT("count")), 0.0);
		}
	}

	// Scenario 2: add_curve (Float), then remove_curve.
	{
		TSharedPtr<FJsonObject> Request = MakeWriteAssetRequest(AnimPath);
		Request->SetStringField(TEXT("curveName"), TEXT("MyCurve"));
		const TSharedPtr<FJsonObject> Added = RunAnimationWriteHandler(
			Registry, TEXT("add_curve"), Request);
		TestTrue(TEXT("add_curve returns an object"), Added.IsValid());
		if (Added.IsValid())
		{
			TestTrue(TEXT("add_curve succeeds"), MCPWriteTestGetBool(Added, TEXT("success")));
			const TArray<TSharedPtr<FJsonValue>>* Curves =
				MCPWriteTestReadArray(Added, TEXT("curves"));
			TestTrue(TEXT("add_curve response carries the curves array"), Curves != nullptr);
			bool bFoundMyCurve = false;
			if (Curves)
			{
				for (const TSharedPtr<FJsonValue>& Item : *Curves)
				{
					const TSharedPtr<FJsonObject>* Entry = nullptr;
					if (!Item->TryGetObject(Entry) || !Entry->IsValid())
					{
						continue;
					}
					if (MCPWriteTestGetString(*Entry, TEXT("name")) == TEXT("MyCurve"))
					{
						bFoundMyCurve = true;
						TestEqual(
							TEXT("MyCurve is a float curve"),
							MCPWriteTestGetString(*Entry, TEXT("type")), FString(TEXT("Float")));
					}
				}
			}
			TestTrue(TEXT("add_curve read-back lists MyCurve"), bFoundMyCurve);
		}

		// Scenario 3: set_curve_keys with three keys, read back through
		// get_curve_keys inside the write response.
		TSharedPtr<FJsonObject> KeysRequest = MakeWriteAssetRequest(AnimPath);
		KeysRequest->SetStringField(TEXT("curveName"), TEXT("MyCurve"));
		TArray<TSharedPtr<FJsonValue>> Keys = {
			MakeShared<FJsonValueObject>([]() {
				TSharedPtr<FJsonObject> Key = MakeShared<FJsonObject>();
				Key->SetNumberField(TEXT("time"), 0.0);
				Key->SetNumberField(TEXT("value"), 0.0);
				Key->SetStringField(TEXT("interp"), TEXT("linear"));
				return Key;
			}()),
			MakeShared<FJsonValueObject>([]() {
				TSharedPtr<FJsonObject> Key = MakeShared<FJsonObject>();
				Key->SetNumberField(TEXT("time"), 1.0);
				Key->SetNumberField(TEXT("value"), 5.0);
				Key->SetStringField(TEXT("interp"), TEXT("linear"));
				return Key;
			}()),
			MakeShared<FJsonValueObject>([]() {
				TSharedPtr<FJsonObject> Key = MakeShared<FJsonObject>();
				Key->SetNumberField(TEXT("time"), 2.0);
				Key->SetNumberField(TEXT("value"), 10.0);
				return Key;
			}()),
		};
		KeysRequest->SetArrayField(TEXT("keys"), Keys);
		const TSharedPtr<FJsonObject> KeysSet = RunAnimationWriteHandler(
			Registry, TEXT("set_curve_keys"), KeysRequest);
		TestTrue(TEXT("set_curve_keys returns an object"), KeysSet.IsValid());
		if (KeysSet.IsValid())
		{
			TestTrue(TEXT("set_curve_keys succeeds"), MCPWriteTestGetBool(KeysSet, TEXT("success")));
			TestEqual(
				TEXT("set_curve_keys reports three keys"),
				MCPWriteTestGetNumber(KeysSet, TEXT("numKeys")), 3.0);
			const TArray<TSharedPtr<FJsonValue>>* KeyList = MCPWriteTestReadArray(KeysSet, TEXT("keys"));
			TestTrue(TEXT("set_curve_keys response carries the keys array"), KeyList != nullptr);
			TestEqual(TEXT("get_curve_keys reads back three keys"), KeyList ? KeyList->Num() : -1, 3);
			if (KeyList && KeyList->Num() == 3)
			{
				const TSharedPtr<FJsonObject>* First = nullptr;
				const TSharedPtr<FJsonObject>* Last = nullptr;
				TestTrue(TEXT("the first key is an object"), (*KeyList)[0]->TryGetObject(First));
				TestTrue(TEXT("the last key is an object"), (*KeyList)[2]->TryGetObject(Last));
				if (First && First->IsValid() && Last && Last->IsValid())
				{
					TestEqual(
						TEXT("the first key keeps its value"),
						MCPWriteTestGetNumber(*First, TEXT("value")), 0.0);
					TestEqual(
						TEXT("the first key keeps its linear interpolation"),
						MCPWriteTestGetString(*First, TEXT("interpMode")), FString(TEXT("linear")));
					TestEqual(
						TEXT("the last key keeps its value"),
						MCPWriteTestGetNumber(*Last, TEXT("value")), 10.0);
					TestEqual(
						TEXT("the last key keeps its default cubic interpolation"),
						MCPWriteTestGetString(*Last, TEXT("interpMode")), FString(TEXT("cubic")));
				}
			}
		}

		// remove_curve: the read-back no longer lists MyCurve (TestCurve from
		// the fixture stays).
		TSharedPtr<FJsonObject> RemoveRequest = MakeWriteAssetRequest(AnimPath);
		RemoveRequest->SetStringField(TEXT("curveName"), TEXT("MyCurve"));
		const TSharedPtr<FJsonObject> Removed = RunAnimationWriteHandler(
			Registry, TEXT("remove_curve"), RemoveRequest);
		TestTrue(TEXT("remove_curve returns an object"), Removed.IsValid());
		if (Removed.IsValid())
		{
			TestTrue(TEXT("remove_curve succeeds"), MCPWriteTestGetBool(Removed, TEXT("success")));
			TestTrue(
				TEXT("remove_curve reports the removal"),
				MCPWriteTestGetBool(Removed, TEXT("removed")));
			const TArray<TSharedPtr<FJsonValue>>* Curves =
				MCPWriteTestReadArray(Removed, TEXT("curves"));
			TestTrue(TEXT("remove_curve response carries the curves array"), Curves != nullptr);
			bool bMyCurveGone = Curves != nullptr;
			if (Curves)
			{
				for (const TSharedPtr<FJsonValue>& Item : *Curves)
				{
					const TSharedPtr<FJsonObject>* Entry = nullptr;
					if (Item->TryGetObject(Entry) && Entry->IsValid()
						&& MCPWriteTestGetString(*Entry, TEXT("name")) == TEXT("MyCurve"))
					{
						bMyCurveGone = false;
						break;
					}
				}
			}
			TestTrue(TEXT("remove_curve read-back no longer lists MyCurve"), bMyCurveGone);
		}
	}

	// Scenario 4: set_bone_track_keys with a constant key [0,0,10]; read the
	// result back through GetBoneTransform at time 0.
	{
		TSharedPtr<FJsonObject> Request = MakeWriteAssetRequest(BoneAnimPath);
		Request->SetStringField(TEXT("boneName"), RootBoneName);
		Request->SetArrayField(TEXT("positions"), MakeWriteVec3List(0.0, 0.0, 10.0));
		Request->SetArrayField(TEXT("rotations"), MakeWriteIdentityQuatList());
		Request->SetArrayField(TEXT("scales"), MakeWriteVec3List(1.0, 1.0, 1.0));
		const TSharedPtr<FJsonObject> Set = RunAnimationWriteHandler(
			Registry, TEXT("set_bone_track_keys"), Request);
		TestTrue(TEXT("set_bone_track_keys returns an object"), Set.IsValid());
		if (Set.IsValid())
		{
			TestTrue(
				TEXT("set_bone_track_keys succeeds"), MCPWriteTestGetBool(Set, TEXT("success")));
			TestEqual(
				TEXT("set_bone_track_keys reports one key"),
				MCPWriteTestGetNumber(Set, TEXT("numKeys")), 1.0);
			// The re-read state: the 0-frame window carries the written key.
			const TArray<TSharedPtr<FJsonValue>>* Positions =
				MCPWriteTestReadArray(Set, TEXT("positions"));
			TestTrue(
				TEXT("set_bone_track_keys response carries the positions array"),
				Positions != nullptr && Positions->Num() == 1);
			if (Positions && Positions->Num() == 1)
			{
				const TArray<TSharedPtr<FJsonValue>>* Pos = nullptr;
				TestTrue(TEXT("the position entry is an array"), (*Positions)[0]->TryGetArray(Pos));
				TestTrue(TEXT("the position entry has three values"), Pos && Pos->Num() == 3);
				if (Pos && Pos->Num() == 3)
				{
					TestEqual(TEXT("the written Z key reads back"), (*Pos)[2]->AsNumber(), 10.0);
				}
			}
		}

		// The evaluated pose at time 0 is the written key.
		FTransform Xf = FTransform::Identity;
		BoneAnim->GetBoneTransform(
			Xf, FSkeletonPoseBoneIndex(RootBoneIdx), 0.0, /*bUseRawData=*/true);
		TestTrue(TEXT("GetBoneTransform at time 0 reports (0,0,10)"), Xf.GetLocation().Equals(FVector(0.0, 0.0, 10.0), 0.01));

		// Three constant keys read back dense through the windowed read.
		TSharedPtr<FJsonObject> ThreeRequest = MakeWriteAssetRequest(BoneAnimPath);
		ThreeRequest->SetStringField(TEXT("boneName"), RootBoneName);
		TArray<TSharedPtr<FJsonValue>> ThreePos;
		TArray<TSharedPtr<FJsonValue>> ThreeRot;
		TArray<TSharedPtr<FJsonValue>> ThreeScale;
		for (int32 i = 0; i < 3; ++i)
		{
			ThreePos.Append(MakeWriteVec3List(0.0, 0.0, 10.0));
			ThreeRot.Append(MakeWriteIdentityQuatList());
			ThreeScale.Append(MakeWriteVec3List(1.0, 1.0, 1.0));
		}
		ThreeRequest->SetArrayField(TEXT("positions"), ThreePos);
		ThreeRequest->SetArrayField(TEXT("rotations"), ThreeRot);
		ThreeRequest->SetArrayField(TEXT("scales"), ThreeScale);
		const TSharedPtr<FJsonObject> SetThree = RunAnimationWriteHandler(
			Registry, TEXT("set_bone_track_keys"), ThreeRequest);
		TestTrue(TEXT("the three-key set_bone_track_keys succeeds"), SetThree.IsValid()
			&& MCPWriteTestGetBool(SetThree, TEXT("success")));
		if (SetThree.IsValid())
		{
			const TArray<TSharedPtr<FJsonValue>>* Positions =
				MCPWriteTestReadArray(SetThree, TEXT("positions"));
			TestTrue(
				TEXT("the read-back covers the three written frames"),
				Positions != nullptr && Positions->Num() == 3);
			bool bAllConstant = Positions != nullptr;
			if (Positions)
			{
				for (const TSharedPtr<FJsonValue>& Item : *Positions)
				{
					const TArray<TSharedPtr<FJsonValue>>* Pos = nullptr;
					if (!Item->TryGetArray(Pos) || !Pos || Pos->Num() != 3
						|| !FMath::IsNearlyEqual((*Pos)[2]->AsNumber(), 10.0, 0.01))
					{
						bAllConstant = false;
						break;
					}
				}
			}
			TestTrue(TEXT("every written frame carries the constant key"), bAllConstant);
		}
	}

	// Scenario 5: copy_bone_pose_between_sequences. The source carries a
	// (10,20,30) root key at frame 0; the copy writes the evaluated pose to
	// every frame of the dest (30 frames -> 31 keys).
	{
		TSharedPtr<FJsonObject> SrcKeysRequest = MakeWriteAssetRequest(SrcPath);
		SrcKeysRequest->SetStringField(TEXT("boneName"), RootBoneName);
		SrcKeysRequest->SetArrayField(TEXT("positions"), MakeWriteVec3List(10.0, 20.0, 30.0));
		SrcKeysRequest->SetArrayField(TEXT("rotations"), MakeWriteIdentityQuatList());
		SrcKeysRequest->SetArrayField(TEXT("scales"), MakeWriteVec3List(1.0, 1.0, 1.0));
		const TSharedPtr<FJsonObject> SrcSet = RunAnimationWriteHandler(
			Registry, TEXT("set_bone_track_keys"), SrcKeysRequest);
		TestTrue(
			TEXT("the source pose key is written"),
			SrcSet.IsValid() && MCPWriteTestGetBool(SrcSet, TEXT("success")));

		TSharedPtr<FJsonObject> CopyRequest = MakeShared<FJsonObject>();
		CopyRequest->SetStringField(TEXT("sourcePath"), SrcPath);
		CopyRequest->SetStringField(TEXT("destPath"), DstPath);
		CopyRequest->SetArrayField(TEXT("boneNames"), {
			MakeShared<FJsonValueString>(RootBoneName),
			MakeShared<FJsonValueString>(FString(TEXT("Nonexistent_Bone"))),
		});
		const TSharedPtr<FJsonObject> Copied = RunAnimationWriteHandler(
			Registry, TEXT("copy_bone_pose_between_sequences"), CopyRequest);
		TestTrue(TEXT("copy_bone_pose returns an object"), Copied.IsValid());
		if (Copied.IsValid())
		{
			TestTrue(
				TEXT("copy_bone_pose succeeds"), MCPWriteTestGetBool(Copied, TEXT("success")));
			// The root bone copied, the unknown name skipped with a reason.
			const TArray<TSharedPtr<FJsonValue>>* CopiedList =
				MCPWriteTestReadArray(Copied, TEXT("copiedBones"));
			TestTrue(
				TEXT("the root bone is reported copied"),
				CopiedList && CopiedList->Num() == 1
					&& (*CopiedList)[0]->AsString() == RootBoneName);
			const TArray<TSharedPtr<FJsonValue>>* SkippedList =
				MCPWriteTestReadArray(Copied, TEXT("skippedBones"));
			TestTrue(
				TEXT("the unknown bone is reported skipped"),
				SkippedList && SkippedList->Num() == 1);
			if (SkippedList && SkippedList->Num() == 1)
			{
				const TSharedPtr<FJsonObject>* Skip = nullptr;
				TestTrue(TEXT("the skip entry is an object"), (*SkippedList)[0]->TryGetObject(Skip));
				if (Skip && Skip->IsValid())
				{
					TestEqual(
						TEXT("the skip names the bone"),
						MCPWriteTestGetString(*Skip, TEXT("boneName")), FString(TEXT("Nonexistent_Bone")));
					TestEqual(
						TEXT("the skip carries a reason"),
						MCPWriteTestGetString(*Skip, TEXT("reason")),
						FString(TEXT("not in source skeleton")));
				}
			}
			// 30 frames plus the start frame, every dest frame keyed.
			TestEqual(
				TEXT("the pose was written to every dest frame"),
				MCPWriteTestGetNumber(Copied, TEXT("keysWrittenPerBone")), 31.0);
			// The dest tracks read back through the response.
			const TArray<TSharedPtr<FJsonValue>>* Tracks =
				MCPWriteTestReadArray(Copied, TEXT("boneTracks"));
			TestTrue(
				TEXT("the response carries one read-back track"),
				Tracks && Tracks->Num() == 1);
			if (Tracks && Tracks->Num() == 1)
			{
				const TSharedPtr<FJsonObject>* Track = nullptr;
				TestTrue(TEXT("the read-back track is an object"), (*Tracks)[0]->TryGetObject(Track));
				if (Track && Track->IsValid())
				{
					const TArray<TSharedPtr<FJsonValue>>* Positions = nullptr;
					TestTrue(
						TEXT("the read-back carries positions"),
						(*Track)->TryGetArrayField(TEXT("positions"), Positions));
					TestTrue(
						TEXT("the read-back covers the 31 written frames"),
						Positions && Positions->Num() == 31);
					bool bAllCopied = Positions != nullptr;
					if (Positions)
					{
						for (const TSharedPtr<FJsonValue>& Item : *Positions)
						{
							const TArray<TSharedPtr<FJsonValue>>* Pos = nullptr;
							if (!Item->TryGetArray(Pos) || !Pos || Pos->Num() != 3
								|| !FMath::IsNearlyEqual((*Pos)[0]->AsNumber(), 10.0, 0.01)
								|| !FMath::IsNearlyEqual((*Pos)[1]->AsNumber(), 20.0, 0.01)
								|| !FMath::IsNearlyEqual((*Pos)[2]->AsNumber(), 30.0, 0.01))
							{
								bAllCopied = false;
								break;
							}
						}
					}
					TestTrue(TEXT("every dest frame carries the copied pose"), bAllCopied);
				}
			}
		}

		// The evaluated dest pose at time 0 is the source's, and the source
		// itself is unchanged: its frame-0 key still reads back as written.
		FTransform DstXf = FTransform::Identity;
		DstAnim->GetBoneTransform(
			DstXf, FSkeletonPoseBoneIndex(RootBoneIdx), 0.0, /*bUseRawData=*/true);
		TestTrue(
			TEXT("GetBoneTransform on the dest reports the copied pose"),
			DstXf.GetLocation().Equals(FVector(10.0, 20.0, 30.0), 0.01));
		FTransform SrcXf = FTransform::Identity;
		SrcAnim->GetBoneTransform(
			SrcXf, FSkeletonPoseBoneIndex(RootBoneIdx), 0.0, /*bUseRawData=*/true);
		TestTrue(
			TEXT("GetBoneTransform on the source is unchanged"),
			SrcXf.GetLocation().Equals(FVector(10.0, 20.0, 30.0), 0.01));

		TSharedPtr<FJsonObject> SrcReadRequest = MakeWriteAssetRequest(SrcPath);
		SrcReadRequest->SetStringField(TEXT("boneName"), RootBoneName);
		SrcReadRequest->SetNumberField(TEXT("startFrame"), 0);
		SrcReadRequest->SetNumberField(TEXT("endFrame"), 0);
		const TSharedPtr<FJsonObject> SrcRead = RunAnimationWriteHandler(
			Registry, TEXT("get_bone_track_keys"), SrcReadRequest);
		TestTrue(
			TEXT("the source track reads back after the copy"),
			SrcRead.IsValid() && MCPWriteTestGetBool(SrcRead, TEXT("success")));
		if (SrcRead.IsValid())
		{
			const TArray<TSharedPtr<FJsonValue>>* Positions =
				MCPWriteTestReadArray(SrcRead, TEXT("positions"));
			bool bSrcUnchanged = Positions && Positions->Num() == 1;
			if (bSrcUnchanged)
			{
				const TArray<TSharedPtr<FJsonValue>>* Pos = nullptr;
				bSrcUnchanged = (*Positions)[0]->TryGetArray(Pos) && Pos && Pos->Num() == 3
					&& FMath::IsNearlyEqual((*Pos)[0]->AsNumber(), 10.0, 0.01)
					&& FMath::IsNearlyEqual((*Pos)[1]->AsNumber(), 20.0, 0.01)
					&& FMath::IsNearlyEqual((*Pos)[2]->AsNumber(), 30.0, 0.01);
			}
			TestTrue(TEXT("the source key is unchanged"), bSrcUnchanged);
		}
	}

	{
		auto Keys = MakeWriteAssetRequest(DstPath);
		Keys->SetStringField(TEXT("boneName"), RootBoneName);
		TArray<TSharedPtr<FJsonValue>> Pos, Rot, Scale;
		for (int32 Frame = 0; Frame <= NumFrames; ++Frame)
		{
			Pos.Append(MakeWriteVec3List(Frame, 0, 0));
			const FQuat Q(FVector::UpVector, Frame * 0.01);
			Rot.Add(MakeShared<FJsonValueArray>(TArray<TSharedPtr<FJsonValue>>{
				MakeShared<FJsonValueNumber>(Q.X), MakeShared<FJsonValueNumber>(Q.Y),
				MakeShared<FJsonValueNumber>(Q.Z), MakeShared<FJsonValueNumber>(Q.W) }));
			Scale.Append(MakeWriteVec3List(1 + Frame * 0.01, 1, 1));
		}
		Keys->SetArrayField(TEXT("positions"), Pos);
		Keys->SetArrayField(TEXT("rotations"), Rot);
		Keys->SetArrayField(TEXT("scales"), Scale);
		auto Set = RunAnimationWriteHandler(Registry, TEXT("set_bone_track_keys"), Keys);
		TestTrue(TEXT("seed moving track"), Set && MCPWriteTestGetBool(Set, TEXT("success")));
		auto Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("sourcePath"), SrcPath);
		Request->SetStringField(TEXT("destPath"), DstPath);
		Request->SetArrayField(TEXT("boneNames"), { MakeShared<FJsonValueString>(RootBoneName) });
		Request->SetBoolField(TEXT("applyToAllDestFrames"), false);
		const bool bHeadless = FParse::Param(FCommandLine::Get(), TEXT("nullrhi")) && FApp::IsUnattended();
		UTransactor* Transactions = GEditor ? GEditor->Trans.Get() : nullptr;
		const FGuid Before = Transactions ? Transactions->GetUndoContext().TransactionId : FGuid();
		auto Result = RunAnimationWriteHandler(Registry, TEXT("copy_bone_pose_between_sequences"), Request);
		TestTrue(TEXT("single-frame copy succeeds"), Result && MCPWriteTestGetBool(Result, TEXT("success")));
		auto Matches = [&](UAnimSequence* Sequence, bool bCopied)
		{
			if (!Sequence) return false;
			for (int32 Frame = 0; Frame <= NumFrames; ++Frame)
			{
				FTransform Actual;
				Sequence->GetBoneTransform(Actual, FSkeletonPoseBoneIndex(RootBoneIdx), Frame / 30.0, true);
				const FTransform Expected(FQuat(FVector::UpVector, Frame * 0.01),
					bCopied && !Frame ? FVector(10, 20, 30) : FVector(Frame, 0, 0),
					FVector(1 + Frame * 0.01, 1, 1));
				if (!Actual.Equals(Expected, 0.001)) return false;
			}
			return true;
		};
		TestTrue(TEXT("only the first pose changes"), Matches(DstAnim, true));
		if (bHeadless)
		{
			// /Temp maps to Saved. A distinct package path prevents LoadObject
			// from returning the original sequence from the object cache.
			const FString Package = TEXT("/Temp/Automation/UEMCP/") + FGuid::NewGuid().ToString()
				+ TEXT("/") + DstAnim->GetName();
			const FString Filename = FPackageName::LongPackageNameToFilename(Package, FPackageName::GetAssetPackageExtension());
			FSavePackageArgs SaveArgs;
			SaveArgs.TopLevelFlags = RF_Public | RF_Standalone;
			SaveArgs.SaveFlags = SAVE_KeepDirty;
			if (TestTrue(TEXT("save fixture"), UPackage::SavePackage(DstAnim->GetPackage(), DstAnim, *Filename, SaveArgs)))
			{
				UAnimSequence* Loaded = LoadObject<UAnimSequence>(nullptr, *(Package + TEXT(".") + DstAnim->GetName()));
				TestTrue(TEXT("all poses survive reload"), Loaded != DstAnim && Matches(Loaded, true));
			}
			const FTransactionContext Last = Transactions ? Transactions->GetUndoContext() : FTransactionContext();
			const bool bOurUndo = Last.TransactionId.IsValid() && Last.TransactionId != Before &&
				Last.Title.EqualTo(NSLOCTEXT("UEMCPBridge", "AnimCopyBonePose", "Animation: copy bone pose between sequences"));
			TestTrue(TEXT("undo restores the prior track"), bOurUndo && GEditor->UndoTransaction() && Matches(DstAnim, false));
			AddInfo(FString::Printf(TEXT("Headless pose round trip: %s"), *Filename));
		}
		Request->SetStringField(TEXT("sourcePath"), DstPath);
		Result = RunAnimationWriteHandler(Registry, TEXT("copy_bone_pose_between_sequences"), Request);
		TestTrue(TEXT("reject self copy"), Result && !MCPWriteTestGetBool(Result, TEXT("success")));
	}

	UEMCPTest::CleanupTestObjects({ Anim, BoneAnim, SrcAnim, DstAnim });
	return true;
}

#endif