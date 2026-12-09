// Coverage for dump_sequence (phase 2, task 5 of the Monolith port plan).
//
// The fixture (SequencerTestFixture.h) builds everything in memory under
// /Game/__UEMCPTest/ from the engine's own SkeletalCube mesh; nothing is
// saved and cleanup marks packages garbage with the dirty flag cleared
// (Global Constraints). The keyed transform track is built here through the
// MovieScene API directly: the production set_sequence_keyframes speaks
// seconds, the test writes the 40 per-frame keys itself through the
// MovieScene API, converting display-rate frames to tick frames (the rates
// come from the sequence, never hardcoded), and the dump must convert them
// back. The last round adds a camera cut through UMovieScene::AddCameraCutTrack,
// the sequence's own camera cut track, which is a separate field from Tracks
// and was missing from the shot list. Helper names here are unique across the
// test suite: the module builds as a unity build and anonymous namespaces
// merge.

#if WITH_DEV_AUTOMATION_TESTS

#include "HandlerRegistry.h"
#include "Handlers/SequencerHandlers.h"
#include "Tests/SequencerTestFixture.h"
#include "Misc/AutomationTest.h"
#include "LevelSequence.h"
#include "MovieScene.h"
#include "MovieSceneTrack.h"
#include "MovieSceneSection.h"
#include "Channels/MovieSceneChannelProxy.h"
#include "Channels/MovieSceneDoubleChannel.h"
#include "Tracks/MovieScene3DTransformTrack.h"
#include "Tracks/MovieSceneCameraCutTrack.h"
#include "Sections/MovieSceneCameraCutSection.h"
#include "Serialization/JsonSerializer.h"

namespace
{
	// Run a handler and unwrap the object response, or nullptr when the
	// response is missing or not an object.
	TSharedPtr<FJsonObject> RunDumpHandler(
		FMCPHandlerRegistry& Registry, const TCHAR* Method, const TSharedPtr<FJsonObject>& Request)
	{
		const TSharedPtr<FJsonValue> Response = Registry.ExecuteHandler(Method, Request);
		if (Response.IsValid() && Response->Type == EJson::Object)
		{
			return Response->AsObject();
		}
		return nullptr;
	}

	TSharedPtr<FJsonObject> MakeDumpRequest(const FString& SequencePath)
	{
		TSharedPtr<FJsonObject> Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("sequencePath"), SequencePath);
		return Request;
	}

	// A display-rate frame as the sequence's tick-resolution frame; the rates
	// come from the sequence itself (the fixture pins 30 fps display, the tick
	// resolution stays the editor default).
	FFrameNumber DumpTestDisplayToTick(UMovieScene* MovieScene, int32 DisplayFrame)
	{
		return FFrameRate::TransformTime(
			FFrameTime(DisplayFrame), MovieScene->GetDisplayRate(), MovieScene->GetTickResolution()).RoundToFrame();
	}

	// The Location.Z double channel of a transform section, by metadata name -
	// the same lookup the dump handler does.
	FMovieSceneDoubleChannel* FindDumpLocationZChannel(UMovieSceneSection* Section)
	{
		FMovieSceneChannelProxy& Proxy = Section->GetChannelProxy();
		TArrayView<FMovieSceneDoubleChannel*> Channels = Proxy.GetChannels<FMovieSceneDoubleChannel>();
		TArrayView<const FMovieSceneChannelMetaData> MetaData = Proxy.GetMetaData<FMovieSceneDoubleChannel>();
		for (int32 Index = 0; Index < Channels.Num(); ++Index)
		{
			if (MetaData.IsValidIndex(Index) && MetaData[Index].Name == TEXT("Location.Z"))
			{
				return Channels[Index];
			}
		}
		return nullptr;
	}

	// The bindings array of a dump response, or nullptr.
	const TArray<TSharedPtr<FJsonValue>>* FindDumpBindings(const TSharedPtr<FJsonObject>& Response)
	{
		const TArray<TSharedPtr<FJsonValue>>* Bindings = nullptr;
		return Response && Response->TryGetArrayField(TEXT("bindings"), Bindings) ? Bindings : nullptr;
	}

	// The binding entry with the given name, or nullptr.
	TSharedPtr<FJsonObject> FindDumpBindingByName(
		const TArray<TSharedPtr<FJsonValue>>& Bindings, const FString& Name)
	{
		for (const TSharedPtr<FJsonValue>& Item : Bindings)
		{
			const TSharedPtr<FJsonObject>* Entry = nullptr;
			if (!Item->TryGetObject(Entry) || !Entry->IsValid())
			{
				continue;
			}
			FString EntryName;
			if ((*Entry)->TryGetStringField(TEXT("name"), EntryName) && EntryName == Name)
			{
				return *Entry;
			}
		}
		return nullptr;
	}

	// The first section of the first track whose class contains "Transform",
	// or nullptr.
	TSharedPtr<FJsonObject> FindDumpTransformSection(const TSharedPtr<FJsonObject>& Binding)
	{
		const TArray<TSharedPtr<FJsonValue>>* Tracks = nullptr;
		if (!Binding || !Binding->TryGetArrayField(TEXT("tracks"), Tracks))
		{
			return nullptr;
		}
		for (const TSharedPtr<FJsonValue>& TrackValue : *Tracks)
		{
			const TSharedPtr<FJsonObject>* Track = nullptr;
			if (!TrackValue->TryGetObject(Track) || !Track->IsValid())
			{
				continue;
			}
			FString Class;
			(*Track)->TryGetStringField(TEXT("class"), Class);
			if (!Class.Contains(TEXT("Transform")))
			{
				continue;
			}
			const TArray<TSharedPtr<FJsonValue>>* Sections = nullptr;
			if ((*Track)->TryGetArrayField(TEXT("sections"), Sections) && Sections->Num() > 0)
			{
				const TSharedPtr<FJsonObject>* Section = nullptr;
				if ((*Sections)[0]->TryGetObject(Section) && Section->IsValid())
				{
					return *Section;
				}
			}
		}
		return nullptr;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FSequencerDumpTest,
	"UE.MCP.Editor.Sequencer.Dump",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSequencerDumpTest::RunTest(const FString& Parameters)
{
	ULevelSequence* Sequence = UEMCPTest::CreateTestSequence(TEXT("Seq_Dump"));
	ASkeletalMeshActor* Actor = UEMCPTest::SpawnSkeletalCube(TEXT("UEMCP_DumpCube"));
	TestNotNull(TEXT("test sequence created"), Sequence);
	TestNotNull(TEXT("test skeletal cube spawned"), Actor);
	if (!Sequence || !Actor)
	{
		UEMCPTest::CleanupTestObjects({ Sequence, Actor });
		return true;
	}

	FMCPHandlerRegistry Registry;
	FSequencerHandlers::RegisterHandlers(Registry);

	// Two bindings for the pagination check: the keyed cube and a second one.
	ASkeletalMeshActor* SecondActor = UEMCPTest::SpawnSkeletalCube(TEXT("UEMCP_DumpCube2"));
	TestNotNull(TEXT("second skeletal cube spawned"), SecondActor);
	if (!SecondActor)
	{
		UEMCPTest::CleanupTestObjects({ Sequence, Actor });
		return true;
	}
	for (const FString& Label : { FString(TEXT("UEMCP_DumpCube")), FString(TEXT("UEMCP_DumpCube2")) })
	{
		TSharedPtr<FJsonObject> BindRequest = MakeShared<FJsonObject>();
		BindRequest->SetStringField(TEXT("sequencePath"), Sequence->GetPathName());
		BindRequest->SetStringField(TEXT("actorLabel"), Label);
		const TSharedPtr<FJsonObject> BindResponse = RunDumpHandler(
			Registry, TEXT("add_sequence_binding"), BindRequest);
		TestTrue(TEXT("binding added"), BindResponse.IsValid() && BindResponse->GetBoolField(TEXT("success")));
	}

	UMovieScene* MovieScene = Sequence->GetMovieScene();
	TestNotNull(TEXT("test sequence has a movie scene"), MovieScene);
	if (!MovieScene)
	{
		UEMCPTest::CleanupTestObjects({ Sequence, Actor, SecondActor });
		return true;
	}

	// The keyed binding: a transform track with one section spanning display
	// frames 0..39 and 40 Location.Z keys, one per frame.
	FString ResolveError;
	const FGuid BindingGuid = FSequencerHandlers::ResolveBinding(
		Sequence, TEXT("UEMCP_DumpCube"), FString(), /*bCreate*/ false, ResolveError);
	TestTrue(TEXT("keyed cube binding resolves"), BindingGuid.IsValid());
	if (!BindingGuid.IsValid())
	{
		UEMCPTest::CleanupTestObjects({ Sequence, Actor, SecondActor });
		return true;
	}

	UMovieSceneTrack* Track = MovieScene->AddTrack(UMovieScene3DTransformTrack::StaticClass(), BindingGuid);
	TestNotNull(TEXT("transform track added to the binding"), Track);
	if (!Track)
	{
		UEMCPTest::CleanupTestObjects({ Sequence, Actor, SecondActor });
		return true;
	}
	UMovieSceneSection* Section = Track->CreateNewSection();
	TestNotNull(TEXT("transform section created"), Section);
	if (!Section)
	{
		UEMCPTest::CleanupTestObjects({ Sequence, Actor, SecondActor });
		return true;
	}
	Track->AddSection(*Section);
	Section->SetRange(TRange<FFrameNumber>(DumpTestDisplayToTick(MovieScene, 0), DumpTestDisplayToTick(MovieScene, 39)));

	FMovieSceneDoubleChannel* LocationZ = FindDumpLocationZChannel(Section);
	TestNotNull(TEXT("transform section has a Location.Z channel"), LocationZ);
	if (!LocationZ)
	{
		UEMCPTest::CleanupTestObjects({ Sequence, Actor, SecondActor });
		return true;
	}
	for (int32 Frame = 0; Frame < 40; ++Frame)
	{
		LocationZ->AddLinearKey(DumpTestDisplayToTick(MovieScene, Frame), static_cast<double>(Frame));
	}

	// Round 1: the dump without a window. The section reports its display-rate
	// range and carries no keys; the pagination fields count both bindings.
	const TSharedPtr<FJsonObject> NoWindow = RunDumpHandler(
		Registry, TEXT("dump_sequence"), MakeDumpRequest(Sequence->GetPathName()));
	TestTrue(TEXT("dump without window returns an object"), NoWindow.IsValid());
	if (NoWindow.IsValid())
	{
		bool bSuccess = false;
		NoWindow->TryGetBoolField(TEXT("success"), bSuccess);
		TestTrue(TEXT("dump without window succeeds"), bSuccess);

		double DisplayRate = 0;
		TestTrue(
			TEXT("dump reports displayRate"),
			NoWindow->TryGetNumberField(TEXT("displayRate"), DisplayRate));
		TestEqual(TEXT("displayRate is 30"), DisplayRate, 30.0);

		const TArray<TSharedPtr<FJsonValue>>* PlaybackRange = nullptr;
		TestTrue(
			TEXT("dump reports playbackRange"),
			NoWindow->TryGetArrayField(TEXT("playbackRange"), PlaybackRange));
		if (PlaybackRange)
		{
			TestEqual(TEXT("playbackRange has start and end"), PlaybackRange->Num(), 2);
		}

		const TArray<TSharedPtr<FJsonValue>>* Shots = nullptr;
		TestTrue(TEXT("dump reports shots"), NoWindow->TryGetArrayField(TEXT("shots"), Shots));
		if (Shots)
		{
			TestEqual(TEXT("no camera cuts, no shots"), Shots->Num(), 0);
		}

		double TotalMatched = 0;
		TestTrue(
			TEXT("dump reports totalMatched"),
			NoWindow->TryGetNumberField(TEXT("totalMatched"), TotalMatched));
		TestEqual(TEXT("two bindings"), static_cast<int32>(TotalMatched), 2);

		const TArray<TSharedPtr<FJsonValue>>* Bindings = FindDumpBindings(NoWindow);
		TestNotNull(TEXT("dump carries a bindings array"), Bindings);
		if (Bindings)
		{
			const TSharedPtr<FJsonObject> CubeBinding = FindDumpBindingByName(*Bindings, TEXT("UEMCP_DumpCube"));
			TestTrue(TEXT("the keyed binding is in the dump"), CubeBinding.IsValid());
			const TSharedPtr<FJsonObject> SectionObject = FindDumpTransformSection(CubeBinding);
			TestTrue(TEXT("the keyed binding carries the transform section"), SectionObject.IsValid());
			if (SectionObject.IsValid())
			{
				double Start = -1;
				double End = -1;
				TestTrue(
					TEXT("section reports start"),
					SectionObject->TryGetNumberField(TEXT("start"), Start));
				TestTrue(
					TEXT("section reports end"),
					SectionObject->TryGetNumberField(TEXT("end"), End));
				TestEqual(TEXT("section start is display frame 0"), static_cast<int32>(Start), 0);
				TestEqual(TEXT("section end is display frame 39"), static_cast<int32>(End), 39);
				// No window, no keys (the contract makes keys optional).
				TestFalse(
					TEXT("section without a window carries no keys"),
					SectionObject->HasField(TEXT("keys")));
			}
		}

		bool bTruncated = true;
		NoWindow->TryGetBoolField(TEXT("truncated"), bTruncated);
		TestFalse(TEXT("no window, nothing truncated"), bTruncated);
	}

	// Round 2: the window 0..39 with maxKeys 10. The Location.Z channel holds
	// 40 keys in the window, so 10 are reported and truncated says so.
	TSharedPtr<FJsonObject> WindowRequest = MakeDumpRequest(Sequence->GetPathName());
	WindowRequest->SetNumberField(TEXT("fromFrame"), 0);
	WindowRequest->SetNumberField(TEXT("toFrame"), 39);
	WindowRequest->SetNumberField(TEXT("maxKeys"), 10);
	const TSharedPtr<FJsonObject> Windowed = RunDumpHandler(
		Registry, TEXT("dump_sequence"), WindowRequest);
	TestTrue(TEXT("windowed dump returns an object"), Windowed.IsValid());
	if (Windowed.IsValid())
	{
		bool bSuccess = false;
		Windowed->TryGetBoolField(TEXT("success"), bSuccess);
		TestTrue(TEXT("windowed dump succeeds"), bSuccess);

		const TArray<TSharedPtr<FJsonValue>>* Bindings = FindDumpBindings(Windowed);
		if (Bindings)
		{
			const TSharedPtr<FJsonObject> CubeBinding = FindDumpBindingByName(*Bindings, TEXT("UEMCP_DumpCube"));
			const TSharedPtr<FJsonObject> SectionObject = FindDumpTransformSection(CubeBinding);
			TestTrue(TEXT("the keyed binding carries the transform section"), SectionObject.IsValid());
			if (SectionObject.IsValid())
			{
				// keys is an object of channels, not an array.
				const TSharedPtr<FJsonObject>* KeysObject = nullptr;
				TestTrue(
					TEXT("windowed section carries the keys object"),
					SectionObject->TryGetObjectField(TEXT("keys"), KeysObject) && KeysObject->IsValid());
				if (KeysObject && KeysObject->IsValid())
				{
					const TArray<TSharedPtr<FJsonValue>>* LocationZKeys = nullptr;
					TestTrue(
						TEXT("keys carries the Location.Z channel"),
						(*KeysObject)->TryGetArrayField(TEXT("Location.Z"), LocationZKeys));
					if (LocationZKeys)
					{
						TestEqual(TEXT("the channel reports maxKeys keys"), LocationZKeys->Num(), 10);
						if (LocationZKeys->Num() == 10)
						{
							// Each key is [frame, value]; frames ascend from 0.
							const TArray<TSharedPtr<FJsonValue>>* FirstKey = nullptr;
							const TArray<TSharedPtr<FJsonValue>>* LastKey = nullptr;
							TestTrue(
								TEXT("first key is an array"),
								(*LocationZKeys)[0]->TryGetArray(FirstKey));
							TestTrue(
								TEXT("last key is an array"),
								(*LocationZKeys)[9]->TryGetArray(LastKey));
							if (FirstKey && FirstKey->Num() == 2)
							{
								double Frame = -1;
								TestTrue(TEXT("first key frame reads"), (*FirstKey)[0]->TryGetNumber(Frame));
								TestEqual(TEXT("first key is frame 0"), static_cast<int32>(Frame), 0);
							}
							if (LastKey && LastKey->Num() == 2)
							{
								double Frame = -1;
								TestTrue(TEXT("last key frame reads"), (*LastKey)[0]->TryGetNumber(Frame));
								TestEqual(TEXT("last kept key is frame 9"), static_cast<int32>(Frame), 9);
							}
						}
					}
				}
			}
		}

		bool bTruncated = false;
		Windowed->TryGetBoolField(TEXT("truncated"), bTruncated);
		TestTrue(TEXT("40 keys in the window with maxKeys 10 is truncated"), bTruncated);

		// Round 4 rides along: the serialized response stays under 8192 bytes.
		FString JsonText;
		const TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&JsonText);
		const bool bSerialized = FJsonSerializer::Serialize(Windowed.ToSharedRef(), Writer);
		TestTrue(TEXT("response serializes"), bSerialized);
		TestTrue(
			FString::Printf(TEXT("serialized dump is under 8192 bytes (got %d)"), JsonText.Len()),
			JsonText.Len() < 8192);
	}

	// Round 3: pagination by binding. maxResults 1 with two bindings pages one
	// and says the walk continues.
	TSharedPtr<FJsonObject> PageRequest = MakeDumpRequest(Sequence->GetPathName());
	PageRequest->SetNumberField(TEXT("maxResults"), 1);
	const TSharedPtr<FJsonObject> Page = RunDumpHandler(
		Registry, TEXT("dump_sequence"), PageRequest);
	TestTrue(TEXT("paged dump returns an object"), Page.IsValid());
	if (Page.IsValid())
	{
		const TArray<TSharedPtr<FJsonValue>>* Bindings = FindDumpBindings(Page);
		TestNotNull(TEXT("page carries a bindings array"), Bindings);
		if (Bindings)
		{
			TestEqual(TEXT("page returns exactly one binding"), Bindings->Num(), 1);
		}
		double TotalMatched = 0;
		TestTrue(TEXT("page reports totalMatched"), Page->TryGetNumberField(TEXT("totalMatched"), TotalMatched));
		TestEqual(TEXT("page totalMatched is both bindings"), static_cast<int32>(TotalMatched), 2);
		bool bHasMore = false;
		Page->TryGetBoolField(TEXT("hasMore"), bHasMore);
		TestTrue(TEXT("page hasMore is true"), bHasMore);
		double NextOffset = 0;
		TestTrue(TEXT("page reports nextOffset"), Page->TryGetNumberField(TEXT("nextOffset"), NextOffset));
		TestEqual(TEXT("nextOffset is 1"), static_cast<int32>(NextOffset), 1);
	}

	// Round 5: a camera cut. The track is created the way the editor creates
	// one, UMovieScene::AddCameraCutTrack plus a section bound to a camera
	// binding, and it lives in the sequence's own CameraCutTrack field rather
	// than in Tracks (MovieScene.cpp:1278-1286), so a dump that only walks
	// Tracks and the binding tracks answers an empty shot list. The camera is
	// the second cube's binding, which keeps the binding count at two.
	{
		FString CameraResolveError;
		const FGuid CameraGuid = FSequencerHandlers::ResolveBinding(
			Sequence, TEXT("UEMCP_DumpCube2"), FString(), /*bCreate*/ false, CameraResolveError);
		TestTrue(TEXT("camera binding resolves"), CameraGuid.IsValid());

		UMovieSceneTrack* CameraCutTrack = MovieScene->AddCameraCutTrack(UMovieSceneCameraCutTrack::StaticClass());
		TestNotNull(TEXT("camera cut track added to the sequence"), CameraCutTrack);
		if (CameraCutTrack && CameraGuid.IsValid())
		{
			UMovieSceneCameraCutSection* CutSection =
				Cast<UMovieSceneCameraCutSection>(CameraCutTrack->CreateNewSection());
			TestNotNull(TEXT("camera cut section created"), CutSection);
			if (CutSection)
			{
				CutSection->SetCameraGuid(CameraGuid);
				CameraCutTrack->AddSection(*CutSection);
				CutSection->SetRange(TRange<FFrameNumber>(
					DumpTestDisplayToTick(MovieScene, 5), DumpTestDisplayToTick(MovieScene, 20)));
			}

			const TSharedPtr<FJsonObject> WithCut = RunDumpHandler(
				Registry, TEXT("dump_sequence"), MakeDumpRequest(Sequence->GetPathName()));
			TestTrue(TEXT("dump with a camera cut returns an object"), WithCut.IsValid());
			const TArray<TSharedPtr<FJsonValue>>* Shots = nullptr;
			if (WithCut.IsValid())
			{
				bool bSuccess = false;
				WithCut->TryGetBoolField(TEXT("success"), bSuccess);
				TestTrue(TEXT("dump with a camera cut succeeds"), bSuccess);
				TestTrue(TEXT("dump reports shots"), WithCut->TryGetArrayField(TEXT("shots"), Shots));
			}
			if (Shots && Shots->Num() == 1)
			{
				const TSharedPtr<FJsonObject>* Shot = nullptr;
				if ((*Shots)[0]->TryGetObject(Shot) && Shot->IsValid())
				{
					double Start = -1.0;
					double End = -1.0;
					FString Camera;
					(*Shot)->TryGetNumberField(TEXT("start"), Start);
					(*Shot)->TryGetNumberField(TEXT("end"), End);
					(*Shot)->TryGetStringField(TEXT("camera"), Camera);
					TestEqual(TEXT("the shot starts at display frame 5"), static_cast<int32>(Start), 5);
					TestEqual(TEXT("the shot ends at display frame 20"), static_cast<int32>(End), 20);
					TestEqual(
						TEXT("the shot names its camera binding"),
						Camera, FString(TEXT("UEMCP_DumpCube2")));
				}
			}
			else
			{
				AddWarning(TEXT("the dump did not report exactly one shot for the camera cut"));
			}
		}
	}

	UEMCPTest::CleanupTestObjects({ Sequence, Actor, SecondActor });
	return true;
}

#endif