// dump_sequence - the compact sequence dump (phase 2, task 5 of the Monolith
// port plan): display rate, playback range, CameraCut shots, and the bindings
// with their tracks and sections, for merges and review without opening
// Sequencer.
//
// Keys are reported only when a fromFrame..toFrame window is given, at most
// maxKeys per channel, with truncated=true when a channel holds more inside
// the window; channels without a key in the window are left out. The channel
// names come from the channel metadata, which for a Control Rig section is
// already "<Control>.<channel>" (a transform control keys "<Control>.Location.X",
// a scalar control "<Control>"; MovieSceneControlRigParameterSection.cpp:365,47
// in 5.5.1) - no "_N" suffix exists in this engine's names, so none is
// stripped, and stripping one blindly would corrupt real control names such as
// Finger_01. Pagination is by binding, the asset.list shape. Every frame in
// the response is a display-rate frame (Global Constraints); the channels
// store tick-resolution frames.

#include "SequencerHandlers.h"

#include "HandlerUtils.h"

#include "LevelSequence.h"
#include "MovieScene.h"
#include "MovieSceneTrack.h"
#include "MovieSceneSection.h"
#include "MovieSceneBinding.h"
#include "MovieScenePossessable.h"
#include "MovieSceneSpawnable.h"
#include "Channels/MovieSceneChannelProxy.h"
#include "Channels/MovieSceneDoubleChannel.h"
#include "Channels/MovieSceneFloatChannel.h"
#include "Channels/MovieSceneBoolChannel.h"
#include "Channels/MovieSceneIntegerChannel.h"
#include "Tracks/MovieSceneCameraCutTrack.h"
#include "Sections/MovieSceneCameraCutSection.h"

namespace
{
	// A binding as the dump paginates it: possessables first, then spawnables.
	// The parent is invalid for spawnables and root possessables. The name is
	// the binding's display name, UMovieScene::GetObjectDisplayName - the name
	// Sequencer shows and bindingName addresses.
	struct FDumpBindingRef
	{
		FString Name;
		FGuid Guid;
		FGuid Parent;
	};

	// A tick-resolution frame as a display-rate frame number (Global
	// Constraints: responses speak display-rate frames).
	int32 DumpToDisplayFrame(FFrameNumber TickFrame, const FFrameRate& TickRate, const FFrameRate& DisplayRate)
	{
		return FFrameRate::TransformTime(FFrameTime(TickFrame), TickRate, DisplayRate).RoundToFrame().Value;
	}

	// The JSON value of one stored key. The overloads let
	// AppendWindowedChannelKeys stay one template over the four channel types.
	TSharedPtr<FJsonValue> DumpChannelKeyValue(const FMovieSceneDoubleValue& Value)
	{
		return MakeShared<FJsonValueNumber>(Value.Value);
	}
	TSharedPtr<FJsonValue> DumpChannelKeyValue(const FMovieSceneFloatValue& Value)
	{
		return MakeShared<FJsonValueNumber>(static_cast<double>(Value.Value));
	}
	TSharedPtr<FJsonValue> DumpChannelKeyValue(bool Value)
	{
		return MakeShared<FJsonValueBoolean>(Value);
	}
	TSharedPtr<FJsonValue> DumpChannelKeyValue(int32 Value)
	{
		return MakeShared<FJsonValueNumber>(Value);
	}

	// The windowed keys of every channel of one type, as
	// {<channel>: [[frame, value], ...]} added into OutKeys: keys whose frame
	// falls inside [FromFrame, ToFrame] (an unset bound is unbounded), at most
	// MaxKeys per channel. bOutTruncated turns true when a channel holds more
	// keys in the window than MaxKeys.
	template<typename ChannelType>
	void AppendWindowedChannelKeys(
		const FMovieSceneChannelProxy& Proxy,
		const TOptional<int32>& FromFrame,
		const TOptional<int32>& ToFrame,
		int32 MaxKeys,
		const FFrameRate& TickRate,
		const FFrameRate& DisplayRate,
		bool& bOutTruncated,
		TSharedRef<FJsonObject> OutKeys)
	{
		TArrayView<ChannelType*> Channels = Proxy.GetChannels<ChannelType>();
		TArrayView<const FMovieSceneChannelMetaData> MetaData = Proxy.GetMetaData<ChannelType>();
		for (int32 ChannelIndex = 0; ChannelIndex < Channels.Num(); ++ChannelIndex)
		{
			ChannelType* Channel = Channels[ChannelIndex];
			if (!Channel || !MetaData.IsValidIndex(ChannelIndex))
			{
				continue;
			}

			const TArrayView<const FFrameNumber>& Times = Channel->GetTimes();
			const auto Values = Channel->GetValues();
			int32 Matched = 0;
			TArray<TSharedPtr<FJsonValue>> Pairs;
			for (int32 KeyIndex = 0; KeyIndex < Times.Num(); ++KeyIndex)
			{
				const int32 DisplayFrame = DumpToDisplayFrame(Times[KeyIndex], TickRate, DisplayRate);
				if (FromFrame.IsSet() && DisplayFrame < FromFrame.GetValue())
				{
					continue;
				}
				if (ToFrame.IsSet() && DisplayFrame > ToFrame.GetValue())
				{
					continue;
				}
				++Matched;
				if (Pairs.Num() < MaxKeys)
				{
					TArray<TSharedPtr<FJsonValue>> Pair;
					Pair.Add(MakeShared<FJsonValueNumber>(DisplayFrame));
					Pair.Add(DumpChannelKeyValue(Values[KeyIndex]));
					Pairs.Add(MakeShared<FJsonValueArray>(Pair));
				}
			}
			if (Matched > MaxKeys)
			{
				bOutTruncated = true;
			}
			if (Matched > 0)
			{
				OutKeys->SetArrayField(MetaData[ChannelIndex].Name.ToString(), Pairs);
			}
		}
	}

	// One section: its display-rate range and, with a window, the windowed
	// keys of its double/float/bool/int channels.
	void DumpSection(
		UMovieSceneSection* Section,
		const TOptional<int32>& FromFrame,
		const TOptional<int32>& ToFrame,
		int32 MaxKeys,
		const FFrameRate& TickRate,
		const FFrameRate& DisplayRate,
		bool& bOutTruncated,
		TSharedRef<FJsonObject> OutSection)
	{
		const TRange<FFrameNumber> Range = Section->GetRange();
		OutSection->SetNumberField(
			TEXT("start"),
			Range.HasLowerBound() ? DumpToDisplayFrame(Range.GetLowerBoundValue(), TickRate, DisplayRate) : 0);
		OutSection->SetNumberField(
			TEXT("end"),
			Range.HasUpperBound() ? DumpToDisplayFrame(Range.GetUpperBoundValue(), TickRate, DisplayRate) : 0);

		if (!FromFrame.IsSet() && !ToFrame.IsSet())
		{
			return; // keys only when a window is given
		}
		TSharedRef<FJsonObject> Keys = MakeShared<FJsonObject>();
		const FMovieSceneChannelProxy& Proxy = Section->GetChannelProxy();
		AppendWindowedChannelKeys<FMovieSceneDoubleChannel>(
			Proxy, FromFrame, ToFrame, MaxKeys, TickRate, DisplayRate, bOutTruncated, Keys);
		AppendWindowedChannelKeys<FMovieSceneFloatChannel>(
			Proxy, FromFrame, ToFrame, MaxKeys, TickRate, DisplayRate, bOutTruncated, Keys);
		AppendWindowedChannelKeys<FMovieSceneBoolChannel>(
			Proxy, FromFrame, ToFrame, MaxKeys, TickRate, DisplayRate, bOutTruncated, Keys);
		AppendWindowedChannelKeys<FMovieSceneIntegerChannel>(
			Proxy, FromFrame, ToFrame, MaxKeys, TickRate, DisplayRate, bOutTruncated, Keys);
		if (Keys->Values.Num() > 0)
		{
			OutSection->SetObjectField(TEXT("keys"), Keys);
		}
	}

	// The tracks of one binding, each {class, sections: [{start, end, keys?}]}.
	void DumpBindingTracks(
		const FMovieSceneBinding& Binding,
		const TOptional<int32>& FromFrame,
		const TOptional<int32>& ToFrame,
		int32 MaxKeys,
		const FFrameRate& TickRate,
		const FFrameRate& DisplayRate,
		bool& bOutTruncated,
		TArray<TSharedPtr<FJsonValue>>& OutTracks)
	{
		for (UMovieSceneTrack* Track : Binding.GetTracks())
		{
			if (!Track)
			{
				continue;
			}
			TSharedRef<FJsonObject> TrackObject = MakeShared<FJsonObject>();
			TrackObject->SetStringField(TEXT("class"), Track->GetClass()->GetName());
			TArray<TSharedPtr<FJsonValue>> Sections;
			for (UMovieSceneSection* Section : Track->GetAllSections())
			{
				if (!Section)
				{
					continue;
				}
				TSharedRef<FJsonObject> SectionObject = MakeShared<FJsonObject>();
				DumpSection(
					Section, FromFrame, ToFrame, MaxKeys, TickRate, DisplayRate, bOutTruncated, SectionObject);
				Sections.Add(MakeShared<FJsonValueObject>(SectionObject));
			}
			TrackObject->SetArrayField(TEXT("sections"), Sections);
			OutTracks.Add(MakeShared<FJsonValueObject>(TrackObject));
		}
	}

	// Every binding of the sequence in dump order: possessables, then
	// spawnables. The name is the binding's display name, the same
	// UMovieScene::GetObjectDisplayName ResolveBindingByName matches
	// bindingName against (a rename override first, then the
	// spawnable's/possessable's name), so the dump, the resolver and Sequencer
	// name a binding the same way.
	void CollectDumpBindings(UMovieScene* MovieScene, TArray<FDumpBindingRef>& OutBindings)
	{
		for (int32 Index = 0; Index < MovieScene->GetPossessableCount(); ++Index)
		{
			const FMovieScenePossessable& Possessable = MovieScene->GetPossessable(Index);
			const FString Name = MovieScene->GetObjectDisplayName(Possessable.GetGuid()).ToString();
			OutBindings.Add({ Name, Possessable.GetGuid(), Possessable.GetParent() });
		}
		for (int32 Index = 0; Index < MovieScene->GetSpawnableCount(); ++Index)
		{
			const FMovieSceneSpawnable& Spawnable = MovieScene->GetSpawnable(Index);
			const FString Name = MovieScene->GetObjectDisplayName(Spawnable.GetGuid()).ToString();
			OutBindings.Add({ Name, Spawnable.GetGuid(), FGuid() });
		}
	}

	// The CameraCut sections of the sequence as {start, end, camera}: the
	// sequence's own camera cut track, its master tracks and its binding tracks
	// alike, the camera named by its binding. Shots are not paginated - a cut
	// hidden behind a binding page would silently change the shot list.
	void DumpShots(
		UMovieScene* MovieScene,
		const FFrameRate& TickRate,
		const FFrameRate& DisplayRate,
		TArray<TSharedPtr<FJsonValue>>& OutShots)
	{
		auto AddCameraCutTrack = [&](UMovieSceneTrack* Track)
		{
			if (!Track || !Track->IsA(UMovieSceneCameraCutTrack::StaticClass()))
			{
				return;
			}
			for (UMovieSceneSection* Section : Track->GetAllSections())
			{
				UMovieSceneCameraCutSection* CameraSection = Cast<UMovieSceneCameraCutSection>(Section);
				if (!CameraSection)
				{
					continue;
				}
				const FGuid CameraGuid = CameraSection->GetCameraBindingID().GetGuid();
				// The camera's display name, read the way the binding names
				// above are: UMovieScene::GetObjectDisplayName (a rename
				// override first, then the spawnable's/possessable's name),
				// not FMovieSceneBinding::GetName(), which on a 5.5 custom
				// binding carries the actor template's name. An invalid guid
				// answers an empty name, as the old FindBinding miss did.
				const FString CameraName = MovieScene->GetObjectDisplayName(CameraGuid).ToString();
				const TRange<FFrameNumber> Range = Section->GetRange();
				TSharedRef<FJsonObject> Shot = MakeShared<FJsonObject>();
				Shot->SetNumberField(
					TEXT("start"),
					Range.HasLowerBound() ? DumpToDisplayFrame(Range.GetLowerBoundValue(), TickRate, DisplayRate) : 0);
				Shot->SetNumberField(
					TEXT("end"),
					Range.HasUpperBound() ? DumpToDisplayFrame(Range.GetUpperBoundValue(), TickRate, DisplayRate) : 0);
				Shot->SetStringField(TEXT("camera"), CameraName);
				OutShots.Add(MakeShared<FJsonValueObject>(Shot));
			}
		};

		// The sequence's own camera cut track. It is a separate field, not an
		// entry of Tracks (UMovieScene::AddCameraCutTrack allocates it on its
		// own, MovieScene.cpp:1278-1286, and GetTracks returns Tracks only,
		// MovieScene.h:687), so walking Tracks alone misses every cut a
		// sequence authored without an open Sequencer has.
		AddCameraCutTrack(MovieScene->GetCameraCutTrack());

		for (UMovieSceneTrack* Track : MovieScene->GetTracks())
		{
			AddCameraCutTrack(Track);
		}
		for (int32 Index = 0; Index < MovieScene->GetPossessableCount(); ++Index)
		{
			const FMovieSceneBinding* Binding = MovieScene->FindBinding(MovieScene->GetPossessable(Index).GetGuid());
			if (Binding)
			{
				for (UMovieSceneTrack* Track : Binding->GetTracks())
				{
					AddCameraCutTrack(Track);
				}
			}
		}
		for (int32 Index = 0; Index < MovieScene->GetSpawnableCount(); ++Index)
		{
			const FMovieSceneBinding* Binding = MovieScene->FindBinding(MovieScene->GetSpawnable(Index).GetGuid());
			if (Binding)
			{
				for (UMovieSceneTrack* Track : Binding->GetTracks())
				{
					AddCameraCutTrack(Track);
				}
			}
		}
	}
}

// dump_sequence - compact sequence dump: display rate, playback range, shots,
// bindings with tracks and sections; windowed keys, paginated by binding.
// Params: sequencePath, fromFrame?, toFrame?, maxKeys? (default 10),
// maxResults? (default 20), offset?.
TSharedPtr<FJsonValue> FSequencerHandlers::DumpSequence(const TSharedPtr<FJsonObject>& Params)
{
	FString SequencePath;
	if (auto Err = RequireString(Params, TEXT("sequencePath"), SequencePath)) return Err;
	ULevelSequence* Sequence = LoadAssetByPath<ULevelSequence>(SequencePath);
	if (!Sequence)
	{
		return MCPError(FString::Printf(TEXT("LevelSequence not found: %s"), *SequencePath));
	}
	UMovieScene* MovieScene = Sequence->GetMovieScene();
	if (!MovieScene)
	{
		return MCPError(TEXT("LevelSequence has no MovieScene"));
	}

	// The keys window: unset bounds are unbounded; neither given means no keys
	// at all (the plan reports keys only with a window).
	TOptional<int32> FromFrame;
	TOptional<int32> ToFrame;
	double FrameValue = 0.0;
	if (Params->TryGetNumberField(TEXT("fromFrame"), FrameValue))
	{
		FromFrame = FMath::RoundToInt32(FrameValue);
	}
	if (Params->TryGetNumberField(TEXT("toFrame"), FrameValue))
	{
		ToFrame = FMath::RoundToInt32(FrameValue);
	}
	const int32 MaxKeys = FMath::Max(1, OptionalInt(Params, TEXT("maxKeys"), 10));
	const int32 MaxResults = FMath::Clamp(OptionalInt(Params, TEXT("maxResults"), 20), 1, 5000);
	const int32 Offset = FMath::Max(0, OptionalInt(Params, TEXT("offset"), 0));

	const FFrameRate DisplayRate = MovieScene->GetDisplayRate();
	const FFrameRate TickRate = MovieScene->GetTickResolution();
	bool bTruncated = false;

	auto Result = MCPSuccess();
	Result->SetNumberField(TEXT("displayRate"), DisplayRate.AsDecimal());

	const TRange<FFrameNumber> PlaybackRange = MovieScene->GetPlaybackRange();
	Result->SetArrayField(TEXT("playbackRange"), {
		MakeShared<FJsonValueNumber>(PlaybackRange.HasLowerBound()
			? DumpToDisplayFrame(PlaybackRange.GetLowerBoundValue(), TickRate, DisplayRate) : 0),
		MakeShared<FJsonValueNumber>(PlaybackRange.HasUpperBound()
			? DumpToDisplayFrame(PlaybackRange.GetUpperBoundValue(), TickRate, DisplayRate) : 0),
	});

	TArray<TSharedPtr<FJsonValue>> Shots;
	DumpShots(MovieScene, TickRate, DisplayRate, Shots);
	Result->SetArrayField(TEXT("shots"), Shots);

	// The bindings page. Keys are only read for the bindings on this page;
	// truncated reports those channels, not the whole sequence.
	TArray<FDumpBindingRef> Bindings;
	CollectDumpBindings(MovieScene, Bindings);
	const int32 Total = Bindings.Num();
	const int32 End = FMath::Min(Offset + MaxResults, Total);
	TArray<TSharedPtr<FJsonValue>> BindingArray;
	for (int32 Index = Offset; Index < End; ++Index)
	{
		const FDumpBindingRef& Ref = Bindings[Index];
		TSharedRef<FJsonObject> BindingObject = MakeShared<FJsonObject>();
		BindingObject->SetStringField(TEXT("name"), Ref.Name);
		BindingObject->SetStringField(TEXT("guid"), Ref.Guid.ToString());
		if (Ref.Parent.IsValid())
		{
			BindingObject->SetStringField(TEXT("parent"), Ref.Parent.ToString());
		}
		TArray<TSharedPtr<FJsonValue>> Tracks;
		if (const FMovieSceneBinding* Binding = MovieScene->FindBinding(Ref.Guid))
		{
			DumpBindingTracks(
				*Binding, FromFrame, ToFrame, MaxKeys, TickRate, DisplayRate, bTruncated, Tracks);
		}
		BindingObject->SetArrayField(TEXT("tracks"), Tracks);
		BindingArray.Add(MakeShared<FJsonValueObject>(BindingObject));
	}
	Result->SetArrayField(TEXT("bindings"), BindingArray);

	// The pagination asset.list established: totalMatched + offset + hasMore +
	// nextOffset, only the requested slice in the payload.
	Result->SetNumberField(TEXT("totalMatched"), Total);
	Result->SetNumberField(TEXT("offset"), Offset);
	const bool bHasMore = End < Total;
	Result->SetBoolField(TEXT("hasMore"), bHasMore);
	if (bHasMore)
	{
		Result->SetNumberField(TEXT("nextOffset"), End);
	}
	Result->SetBoolField(TEXT("truncated"), bTruncated);
	return MCPResult(Result);
}