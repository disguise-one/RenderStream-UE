#pragma once

#include "RenderStreamLink.h"
#include "CoreMinimal.h"
#include "UObject/CoreNative.h"
#include "RenderStreamChannelDefinition.h"
#include "ShowFlags.h"
#include "RenderStreamChannelCacheAsset.generated.h"

//DECLARE_LOG_CATEGORY_EXTERN(LogRenderStreamChannelCacheAsset, Log, All);

UENUM()
enum class RenderStreamParameterType : uint8
{
    Float,
    Image,
    Pose,
    Transform,
    Text,
    Event,
    Skeleton,
    Array,
};

RENDERSTREAM_API RenderStreamLink::RemoteParameterType RenderStreamParameterTypeToLink(RenderStreamParameterType type);

USTRUCT()
struct FRenderStreamExposedParameterEntry
{
public:
    GENERATED_BODY()

    UPROPERTY(EditAnywhere, Category = "ExposedParameter")
    FString Group;
    UPROPERTY(EditAnywhere, Category = "ExposedParameter")
    FString DisplayName;
    UPROPERTY(EditAnywhere, Category = "ExposedParameter")
    FString Key;
    UPROPERTY(EditAnywhere, Category = "ExposedParameter")
    RenderStreamParameterType Type;
    UPROPERTY(EditAnywhere, Category = "ExposedParameter")
    float Min;
    UPROPERTY(EditAnywhere, Category = "ExposedParameter")
    float Max;
    UPROPERTY(EditAnywhere, Category = "ExposedParameter")
    float Step;
    UPROPERTY(EditAnywhere, Category = "ExposedParameter")
    FString DefaultValue;
    UPROPERTY(EditAnywhere, Category = "ExposedParameter")
    TArray<FString> Options;
    UPROPERTY(EditAnywhere, Category = "ExposedParameter")
    uint32 NumElements = 0;
    UPROPERTY(EditAnywhere, Category = "ExposedParameter")
    int32 DmxOffset;
    UPROPERTY(EditAnywhere, Category = "ExposedParameter")
    uint32 DmxType;
};

USTRUCT()
struct FRenderStreamChannelInfo
{
public:
    GENERATED_BODY()

    FRenderStreamChannelInfo() : ShowFlags(EShowFlagInitMode::ESFIM_Game)
    {}
    
    UPROPERTY(EditAnywhere, Category = "ChannelInfo")
    FString Name;
    UPROPERTY(EditAnywhere, Category = "ChannelInfo")
    FPostProcessSettings PostProcessSettings;

    FEngineShowFlags ShowFlags;
};

UCLASS(ClassGroup = (RenderStream))
class RENDERSTREAM_API URenderStreamChannelCacheAsset : public UObject
{
public:
    GENERATED_BODY()

    UPROPERTY(BlueprintReadOnly, EditAnywhere, Category = "ChannelCacheAsset")
    FSoftObjectPath Level;
    UPROPERTY(BlueprintReadOnly, EditAnywhere, Category = "ChannelCacheAsset")
    TSet<FSoftObjectPath> SubLevels;
    UPROPERTY(BlueprintReadOnly, EditAnywhere, Category = "ChannelCacheAsset")
    TSet<FString> Channels;
    UPROPERTY(EditAnywhere, Category = "ChannelCacheAsset")
    TArray<FRenderStreamExposedParameterEntry> ExposedParams;

    UPROPERTY(EditAnywhere, Category = "ChannelCacheAsset")
    TMap<FString, FRenderStreamChannelInfo> ChannelInfoMap;

    // Plugin version that wrote this cache. A cache from another version is rebuilt.
    UPROPERTY(VisibleAnywhere, Category = "ChannelCacheAsset")
    FString PluginVersion;

    // Transient: populated during cache build, consumed by validation to detect same-level duplicates
    TMap<FString, TArray<FString>> ChannelToActors;
};
