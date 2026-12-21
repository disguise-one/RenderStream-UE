// Copyright 1998-2019 Epic Games, Inc. All Rights Reserved.


#include "RenderStreamEditorModule.h"
#include "Modules/ModuleManager.h"

#include "Editor.h"
#include "Editor/UnrealEdEngine.h"
#include "ObjectTools.h"
#include "PropertyEditorDelegates.h"
#include "PropertyEditorModule.h"
#include "UObject/UObjectBase.h"
#include "UObject/ObjectSaveContext.h"
#include "UObject/SavePackage.h"
#include "Engine/AssetManager.h"
#include "Engine/LevelStreaming.h"
#include "Engine/LevelScriptActor.h"
#include "Engine/World.h"
#include "Engine/TextureRenderTarget2D.h"

#include "ISettingsModule.h"
#include "RenderStreamChannelCacheAsset.h"
#include "RenderStreamChannelDefinition.h"
#include "RenderStreamBlueprint.h"
#include "RenderStreamCustomization.h"
#include "RenderStreamSceneSelector.h"
#include "RenderStreamSettings.h"
#include "RenderStreamValidation.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Engine/ObjectLibrary.h"
#include "SourceControlHelpers.h"

#include "Runtime/Launch/Resources/Version.h"
#include "GeneralProjectSettings.h"
#include "Engine/RendererSettings.h"

#include "RenderStream/Public/RenderStreamLink.h"
#include <set>
#include <string>
#include <vector>

#include "FileHelpers.h"
#include "GameMapsSettings.h"
#include "Settings/ProjectPackagingSettings.h"
#include "PackageTools.h"
#include "HAL/FileManager.h"
#include "Misc/PackageName.h"
#include "UObject/UObjectIterator.h"
#include "AssetCompilingManager.h"
#include "DynamicRHI.h"
#include "RenderingThread.h"
#include "RHIStats.h"

#include "Logging/MessageLog.h"
#include "Misc/UObjectToken.h"
#include "MessageLogInitializationOptions.h"
#include "MessageLogModule.h"
#include "IMessageLogListing.h"

#include "DesktopPlatformModule.h"
#include "IDesktopPlatform.h"
#include "Misc/FileHelper.h"

#include "LevelEditor.h"
#include "LevelEditorActions.h"
#include "Framework/Commands/UICommandList.h"

#include "Interfaces/IPluginManager.h"
#include "Brushes/SlateImageBrush.h"
#include "Styling/SlateStyle.h"
#include "Styling/SlateStyleRegistry.h"

DEFINE_LOG_CATEGORY(LogRenderStreamEditor);

#define LOCTEXT_NAMESPACE "RenderStreamEditor"

const FString CacheFolder = TEXT("/Game/" RS_PLUGIN_NAME "/Cache");
const FString ContentFolder = TEXT("/Game");

// Build configurations that were requested
static const TCHAR* const PackagingConfigurations[] = { TEXT("DebugGame"), TEXT("Development"), TEXT("Shipping") };

static const FName RenderStreamStyleSetName = TEXT("RenderStreamEditorStyle");
static const FName PackageForRenderStreamIconName = TEXT("RenderStreamEditor.PackageForRenderStream");
static TSharedPtr<FSlateStyleSet> RenderStreamStyleSet;

static void RegisterStyleSet()
{
    if (RenderStreamStyleSet.IsValid())
        return;

    const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT(RS_PLUGIN_NAME));
    if (!Plugin.IsValid())
        return;

    RenderStreamStyleSet = MakeShared<FSlateStyleSet>(RenderStreamStyleSetName);
    RenderStreamStyleSet->SetContentRoot(FPaths::Combine(Plugin->GetBaseDir(), TEXT("Resources")));
    RenderStreamStyleSet->Set(PackageForRenderStreamIconName, new FSlateVectorImageBrush(RenderStreamStyleSet->RootToContentDir(TEXT("PackagingIcon"), TEXT(".svg")), FVector2D(20.f, 20.f)));

    FSlateStyleRegistry::RegisterSlateStyle(*RenderStreamStyleSet);
}

static void UnregisterStyleSet()
{
    if (!RenderStreamStyleSet.IsValid())
        return;

    FSlateStyleRegistry::UnRegisterSlateStyle(*RenderStreamStyleSet);
    RenderStreamStyleSet.Reset();
}

TSharedRef<IDetailCustomization> MakeDefinitionCustomizationInstance()
{
    return MakeShareable(new FDefinitionCustomization);
}

TSharedRef<IDetailCustomization> MakeSettingsCustomizationInstance()
{
    return MakeShareable(new FSettingsCustomization);
}

void FRenderStreamEditorModule::StartupModule()
{
    {
        auto& PropertyModule = FModuleManager::LoadModuleChecked< FPropertyEditorModule >("PropertyEditor");

        PropertyModule.RegisterCustomClassLayout(
            "RenderStreamChannelDefinition",
            FOnGetDetailCustomizationInstance::CreateStatic(&MakeDefinitionCustomizationInstance)
        );
        PropertyModule.RegisterCustomClassLayout(
            "RenderStreamSettings",
            FOnGetDetailCustomizationInstance::CreateStatic(&MakeSettingsCustomizationInstance)
        );


        PropertyModule.NotifyCustomizationModuleChanged();

        UToolMenus::RegisterStartupCallback(FSimpleMulticastDelegate::FDelegate::CreateRaw(
            this, &FRenderStreamEditorModule::RegisterToolBarButton));

        UToolMenus::RegisterStartupCallback(FSimpleMulticastDelegate::FDelegate::CreateRaw(
            this, &FRenderStreamEditorModule::RegisterSaveCommandOverrides));
    }

    RemoveStaleShippingConfig();

    FEditorDelegates::PostSaveExternalActors.AddRaw(this, &FRenderStreamEditorModule::OnPostSaveWorld);
    FEditorDelegates::PostSaveWorldWithContext.AddRaw(this, &FRenderStreamEditorModule::OnPostSaveWorldContext);
    FEditorDelegates::OnAssetsDeleted.AddRaw(this, &FRenderStreamEditorModule::OnAssetsDeleted);
    FCoreDelegates::OnBeginFrame.AddRaw(this, &FRenderStreamEditorModule::OnBeginFrame);
    FCoreDelegates::OnPostEngineInit.AddRaw(this, &FRenderStreamEditorModule::OnPostEngineInit);
    FCoreUObjectDelegates::OnObjectPropertyChanged.AddRaw(this, &FRenderStreamEditorModule::OnObjectPostEditChange);
    FEditorDelegates::OnShutdownPostPackagesSaved.AddRaw(this, &FRenderStreamEditorModule::OnShutdownPostPackagesSaved);

    // Create a validation message log
    FMessageLogModule& MessageLogModule = FModuleManager::LoadModuleChecked<FMessageLogModule>("MessageLog");
    FMessageLogInitializationOptions InitOptions;
    InitOptions.bShowPages = false;
    InitOptions.bAllowClear = true;
    InitOptions.bShowFilters = true;
    MessageLogModule.RegisterLogListing("RenderStreamValidation", NSLOCTEXT("RenderStreamValidation", "RenderStreamValidationLogLabel", "Renderstream Validation"), InitOptions);
}

void FRenderStreamEditorModule::ShutdownModule()
{
    if (FModuleManager::Get().IsModuleLoaded("PropertyEditor"))
    {
        auto& PropertyModule = FModuleManager::LoadModuleChecked<FPropertyEditorModule>("PropertyEditor");
        PropertyModule.UnregisterCustomClassLayout("RenderStreamChannelDefinition");
        PropertyModule.UnregisterCustomClassLayout("RenderStreamSettings");
    }

    FEditorDelegates::PostSaveExternalActors.RemoveAll(this);
    FEditorDelegates::PostSaveWorldWithContext.RemoveAll(this);
    FEditorDelegates::OnAssetsDeleted.RemoveAll(this);
    FCoreDelegates::OnBeginFrame.RemoveAll(this);
    FCoreDelegates::OnPostEngineInit.RemoveAll(this);
    FCoreUObjectDelegates::OnObjectPropertyChanged.RemoveAll(this);
    FEditorDelegates::OnShutdownPostPackagesSaved.RemoveAll(this);
    if (GEditor)
        GEditor->OnBlueprintCompiled().RemoveAll(this);

    RestoreSaveCommandOverrides();

    UnregisterSettings();

    if (FModuleManager::Get().IsModuleLoaded("MessageLog"))
    {
        // unregister message log
        FMessageLogModule& MessageLogModule = FModuleManager::GetModuleChecked<FMessageLogModule>("MessageLog");
        MessageLogModule.UnregisterLogListing("RenderStreamValidation");
    }

    UnregisterStyleSet();
}

FString FRenderStreamEditorModule::StreamName()
{
    return FString(FApp::GetProjectName()) + "_Editor"; // TODO: to support editor this will have to not be like this
}

void FRenderStreamEditorModule::DeleteCaches(const TArray<FAssetData>& InCachesToDelete)
{
    TArray<UObject*> Objects;
    for (const FAssetData& Cache : InCachesToDelete)
    {
        UPackage* Package = Cast<UPackage>(Cache.GetAsset());
        if (Package)
        {
            UObject* Asset = Package->FindAssetInPackage();
            if (Asset)
            {
                Objects.Push(Package->FindAssetInPackage());
            }
        }
    }

    if (Objects.Num() > 0) // Actually stalls for ages even if empty.
        ObjectTools::ForceDeleteObjects(Objects, false);
}

void CreateFieldInternal(FRenderStreamExposedParameterEntry& parameter, FString group, FString displayName_, FString suffix, FString key_, FString undecoratedSuffix, RenderStreamParameterType type, float min = 0.f, float max = 255.f, float step = 1.f, FString defaultValue = "0", TArray<FString> options = {})
{
    FString key = key_ + (undecoratedSuffix.IsEmpty() ? "" : "_" + undecoratedSuffix);
    FString displayName = displayName_ + (suffix.IsEmpty() ? "" : " " + suffix);

    if (options.Num() > 0)
    {
        min = 0;
        max = options.Num() - 1;
        step = 1;
    }

    parameter.Group = group;
    parameter.DisplayName = displayName;
    parameter.Key = key;
    parameter.Type = type;
    parameter.Min = min;
    parameter.Max = max;
    parameter.Step = step;
    parameter.DefaultValue = defaultValue;
    parameter.Options = options;
    parameter.DmxOffset = -1; // Auto
    parameter.DmxType = 2; // Dmx16BigEndian
}

void CreateField(FRenderStreamExposedParameterEntry& parameter, FString group, FString displayName_, FString suffix, FString key_, FString undecoratedSuffix, RenderStreamParameterType type, float min, float max, float step, float defaultValue, TArray<FString> options = {})
{
    check(type == RenderStreamParameterType::Float || type == RenderStreamParameterType::Event);
    CreateFieldInternal(parameter, group, displayName_, suffix, key_, undecoratedSuffix, type, min, max, step, FString::SanitizeFloat(defaultValue), options);
}

void CreateField(FRenderStreamExposedParameterEntry& parameter, FString group, FString displayName_, FString suffix, FString key_, FString undecoratedSuffix, RenderStreamParameterType type, FString defaultValue)
{
    check(type == RenderStreamParameterType::Text);
    CreateFieldInternal(parameter, group, displayName_, suffix, key_, undecoratedSuffix, type, 0, 0, 0, defaultValue);
}

void CreateField(FRenderStreamExposedParameterEntry& parameter, FString group, FString displayName_, FString suffix, FString key_, FString undecoratedSuffix, RenderStreamParameterType type)
{
    check(type != RenderStreamParameterType::Float);
    check(type != RenderStreamParameterType::Text);
    check(type != RenderStreamParameterType::Array);
    CreateFieldInternal(parameter, group, displayName_, suffix, key_, undecoratedSuffix, type, 0, 0, 0, "");
}

void CreateField(FRenderStreamExposedParameterEntry& parameter, FString group, FString displayName_, FString suffix, FString key_, FString undecoratedSuffix, RenderStreamParameterType type, float min, float max, float step, float defaultValue, uint32 nElements)
{
    check(type == RenderStreamParameterType::Array);
    CreateFieldInternal(parameter, group, displayName_, suffix, key_, undecoratedSuffix, type, min, max, step, FString::SanitizeFloat(defaultValue));
    parameter.NumElements = nElements;
}


static void ConvertFields(RenderStreamLink::RemoteParameter* outputIterator, const TArray<FRenderStreamExposedParameterEntry>& input)
{
    for (const FRenderStreamExposedParameterEntry& entry : input)
    {
        RenderStreamLink::RemoteParameter& parameter = *outputIterator++;

        parameter.group = _strdup(TCHAR_TO_UTF8(*entry.Group));
        parameter.displayName = _strdup(TCHAR_TO_UTF8(*entry.DisplayName));
        parameter.key = _strdup(TCHAR_TO_UTF8(*entry.Key));
        parameter.type = RenderStreamParameterTypeToLink(entry.Type);
        if (parameter.type == RenderStreamLink::RS_PARAMETER_NUMBER || parameter.type == RenderStreamLink::RS_PARAMETER_ARRAY)
        {
            parameter.defaults.number.min = entry.Min;
            parameter.defaults.number.max = entry.Max;
            parameter.defaults.number.step = entry.Step;
            parameter.defaults.number.defaultValue = FCString::Atof(*entry.DefaultValue);
        }
        else if (parameter.type == RenderStreamLink::RS_PARAMETER_TEXT)
        {
            parameter.defaults.text.defaultValue = _strdup(TCHAR_TO_UTF8(*entry.DefaultValue));
        }
        parameter.nOptions = uint32_t(entry.Options.Num());
        parameter.options = static_cast<const char**>(malloc(parameter.nOptions * sizeof(const char*)));
        for (size_t j = 0; j < parameter.nOptions; ++j)
        {
            parameter.options[j] = _strdup(TCHAR_TO_UTF8(*entry.Options[j]));
        }
        parameter.dmxOffset = -1; // Auto
        parameter.dmxType = RenderStreamLink::RS_DMX_16_BE;
        parameter.flags = RenderStreamLink::REMOTEPARAMETER_NO_FLAGS;
        parameter.nElements = entry.NumElements;
    }
}

TArray<FString> EnumOptions(const FNumericProperty* NumericProperty)
{
    TArray<FString> Options;
    if (!NumericProperty->IsEnum())
        return Options;

    const UEnum* Enum = NumericProperty->GetIntPropertyEnum();
    if (!Enum)
        return Options;

    const int64 Max = Enum->GetMaxEnumValue();
    for (int64 i = 0; i < Max; ++i)
        Options.Push(Enum->GetDisplayNameTextByIndex(i).ToString());
    return Options;
}

void GenerateParameters(TArray<FRenderStreamExposedParameterEntry>& Parameters, const AActor* Root)
{
    if (!Root)
        return;

    const URenderStreamSettings* settings = GetDefault<URenderStreamSettings>();
    if (settings->GenerateEvents)
    {
        for (UFunction* func : RenderStreamSceneSelector::GetEvents(Root))
        {
            const FString Name = func->GetName();
            const FString Category = "Custom Events";
            UE_LOG(LogRenderStreamEditor, Log, TEXT("Exposed custom event: %s"), *Name);
            CreateField(Parameters.Emplace_GetRef(), Category, Name, "", Name, "", RenderStreamParameterType::Event);
        }
    }

    for (FProperty* Property : RenderStreamSceneSelector::GetProperties(Root))
    {
        const FString Name = Property->GetName();
        const FString Category = Property->GetMetaData("Category");
        if (const FBoolProperty* BoolProperty = CastField<const FBoolProperty>(Property))
        {
            const bool v = BoolProperty->GetPropertyValue_InContainer(Root);
            UE_LOG(LogRenderStreamEditor, Log, TEXT("Exposed bool property: %s is %d"), *Name, v);
            CreateField(Parameters.Emplace_GetRef(), Category, Name, "", Name, "", RenderStreamParameterType::Float, 0.f, 1.f, 1.f, v ? 1.f : 0.f, { "Off", "On" });
        }
        else if (const FByteProperty* ByteProperty = CastField<const FByteProperty>(Property))
        {
            const uint8 v = ByteProperty->GetPropertyValue_InContainer(Root);
            TArray<FString> Options = EnumOptions(ByteProperty);
            UE_LOG(LogRenderStreamEditor, Log, TEXT("Exposed int property: %s is %d [%s]"), *Name, v, *FString::Join(Options, TEXT(",")));
            const bool HasLimits = Property->HasMetaData("ClampMin") && Property->HasMetaData("ClampMax");
            const float Min = HasLimits ? FCString::Atof(*Property->GetMetaData("ClampMin")) : 0;
            const float Max = HasLimits ? FCString::Atof(*Property->GetMetaData("ClampMax")) : 255;
            CreateField(Parameters.Emplace_GetRef(), Category, Name, "", Name, "", RenderStreamParameterType::Float, Min, Max, 1.f, float(v), Options);
        }
        else if (const FIntProperty* IntProperty = CastField<const FIntProperty>(Property))
        {
            const int32 v = IntProperty->GetPropertyValue_InContainer(Root);
            TArray<FString> Options = EnumOptions(IntProperty);
            UE_LOG(LogRenderStreamEditor, Log, TEXT("Exposed int property: %s is %d [%s]"), *Name, v, *FString::Join(Options, TEXT(",")));
            const bool HasLimits = Property->HasMetaData("ClampMin") && Property->HasMetaData("ClampMax");
            const float Min = HasLimits ? FCString::Atof(*Property->GetMetaData("ClampMin")) : -1000;
            const float Max = HasLimits ? FCString::Atof(*Property->GetMetaData("ClampMax")) : +1000;
            CreateField(Parameters.Emplace_GetRef(), Category, Name, "", Name, "", RenderStreamParameterType::Float, Min, Max, 1.f, float(v), Options);
        }
        else if (const FDoubleProperty* DoubleProperty = CastField<const FDoubleProperty>(Property)) //Property defined as a float in the blueprint
        {
            const float v = DoubleProperty->GetPropertyValue_InContainer(Root);
            UE_LOG(LogRenderStreamEditor, Log, TEXT("Exposed float property: %s is %f"), *Name, v);
            const bool HasLimits = Property->HasMetaData("ClampMin") && Property->HasMetaData("ClampMax");
            const float Min = HasLimits ? FCString::Atof(*Property->GetMetaData("ClampMin")) : -1;
            const float Max = HasLimits ? FCString::Atof(*Property->GetMetaData("ClampMax")) : +1;
            CreateField(Parameters.Emplace_GetRef(), Category, Name, "", Name, "", RenderStreamParameterType::Float, Min, Max, 0.001f, v);
        }
        else if (const FFloatProperty* FloatProperty = CastField<const FFloatProperty>(Property))
        {
            const float v = FloatProperty->GetPropertyValue_InContainer(Root);
            UE_LOG(LogRenderStreamEditor, Log, TEXT("Exposed float property: %s is %f"), *Name, v);
            const bool HasLimits = Property->HasMetaData("ClampMin") && Property->HasMetaData("ClampMax");
            const float Min = HasLimits ? FCString::Atof(*Property->GetMetaData("ClampMin")) : -1;
            const float Max = HasLimits ? FCString::Atof(*Property->GetMetaData("ClampMax")) : +1;
            CreateField(Parameters.Emplace_GetRef(), Category, Name, "", Name, "", RenderStreamParameterType::Float, Min, Max, 0.001f, v);
        }
        else if (const FStructProperty* StructProperty = CastField<const FStructProperty>(Property))
        {
            const void* StructAddress = StructProperty->ContainerPtrToValuePtr<void>(Root);
            if (StructProperty->Struct == TBaseStructure<FVector>::Get())
            {
                FVector v;
                const bool HasLimits = Property->HasMetaData("ClampMin") && Property->HasMetaData("ClampMax");
                const float Min = HasLimits ? FCString::Atof(*Property->GetMetaData("ClampMin")) : -1;
                const float Max = HasLimits ? FCString::Atof(*Property->GetMetaData("ClampMax")) : +1;
                StructProperty->CopyCompleteValue(&v, StructAddress);
                UE_LOG(LogRenderStreamEditor, Log, TEXT("Exposed vector property: %s is <%f, %f, %f>"), *Name, v.X, v.Y, v.Z);
                CreateField(Parameters.Emplace_GetRef(), Category, Name, "x", Name, "x", RenderStreamParameterType::Float, Min, Max, 0.001f, v.X);
                CreateField(Parameters.Emplace_GetRef(), Category, Name, "y", Name, "y", RenderStreamParameterType::Float, Min, Max, 0.001f, v.Y);
                CreateField(Parameters.Emplace_GetRef(), Category, Name, "z", Name, "z", RenderStreamParameterType::Float, Min, Max, 0.001f, v.Z);
            }
            else if (StructProperty->Struct == TBaseStructure<FColor>::Get())
            {
                FColor v;
                StructProperty->CopyCompleteValue(&v, StructAddress);
                UE_LOG(LogRenderStreamEditor, Log, TEXT("Exposed colour property: %s is <%d, %d, %d, %d>"), *Name, v.R, v.G, v.B, v.A);
                CreateField(Parameters.Emplace_GetRef(), Category, Name, "r", Name, "r", RenderStreamParameterType::Float, 0.f, 1.f, 0.0001f, v.R / 255.f);
                CreateField(Parameters.Emplace_GetRef(), Category, Name, "g", Name, "g", RenderStreamParameterType::Float, 0.f, 1.f, 0.0001f, v.G / 255.f);
                CreateField(Parameters.Emplace_GetRef(), Category, Name, "b", Name, "b", RenderStreamParameterType::Float, 0.f, 1.f, 0.0001f, v.B / 255.f);
                CreateField(Parameters.Emplace_GetRef(), Category, Name, "a", Name, "a", RenderStreamParameterType::Float, 0.f, 1.f, 0.0001f, v.A / 255.f);
            }
            else if (StructProperty->Struct == TBaseStructure<FLinearColor>::Get())
            {
                FLinearColor v;
                StructProperty->CopyCompleteValue(&v, StructAddress);
                UE_LOG(LogRenderStreamEditor, Log, TEXT("Exposed linear colour property: %s is <%f, %f, %f, %f>"), *Name, v.R, v.G, v.B, v.A);
                CreateField(Parameters.Emplace_GetRef(), Category, Name, "r", Name, "r", RenderStreamParameterType::Float, 0.f, 1.f, 0.0001f, v.R);
                CreateField(Parameters.Emplace_GetRef(), Category, Name, "g", Name, "g", RenderStreamParameterType::Float, 0.f, 1.f, 0.0001f, v.G);
                CreateField(Parameters.Emplace_GetRef(), Category, Name, "b", Name, "b", RenderStreamParameterType::Float, 0.f, 1.f, 0.0001f, v.B);
                CreateField(Parameters.Emplace_GetRef(), Category, Name, "a", Name, "a", RenderStreamParameterType::Float, 0.f, 1.f, 0.0001f, v.A);
            }
            else if (StructProperty->Struct == TBaseStructure<FTransform>::Get())
            {
                UE_LOG(LogRenderStreamEditor, Log, TEXT("Exposed transform property: %s"), *Name);
                CreateField(Parameters.Emplace_GetRef(), Category, Name, "", Name, "", RenderStreamParameterType::Transform);
            }
            else if (StructProperty->Struct == TBaseStructure<FRotator>::Get())
            {
                FRotator r;
                const bool HasLimits = Property->HasMetaData("ClampMin") && Property->HasMetaData("ClampMax");
                // Rotators use RUUs where 65536 is equal to 360 degrees.
                const float Min = HasLimits ? FCString::Atof(*Property->GetMetaData("ClampMin")) : -65536;
                const float Max = HasLimits ? FCString::Atof(*Property->GetMetaData("ClampMax")) : +65536;
                StructProperty->CopyCompleteValue(&r, StructAddress);
                UE_LOG(LogRenderStreamEditor, Log, TEXT("Exposed rotator property: %s is <%f, %f, %f>"), *Name, r.Yaw, r.Pitch, r.Roll);
                CreateField(Parameters.Emplace_GetRef(), Category, Name, "yaw", Name, "yaw", RenderStreamParameterType::Float, Min, Max, 0.001f, r.Yaw);
                CreateField(Parameters.Emplace_GetRef(), Category, Name, "pitch", Name, "pitch", RenderStreamParameterType::Float, Min, Max, 0.001f, r.Pitch);
                CreateField(Parameters.Emplace_GetRef(), Category, Name, "roll", Name, "roll", RenderStreamParameterType::Float, Min, Max, 0.001f, r.Roll);
            }
            else
            {
                UE_LOG(LogRenderStreamEditor, Log, TEXT("Exposed struct property: %s"), *Name);
            }
        }
        else if (const FObjectProperty* ObjectProperty = CastField<const FObjectProperty>(Property))
        {
            const void* ObjectAddress = ObjectProperty->ContainerPtrToValuePtr<void>(Root);
            UObject* o = ObjectProperty->GetObjectPropertyValue(ObjectAddress);
            if (const UTextureRenderTarget2D* Texture = Cast<const UTextureRenderTarget2D>(o))
            {
                UE_LOG(LogRenderStreamEditor, Log, TEXT("Exposed render texture property: %s"), *Name);
                CreateField(Parameters.Emplace_GetRef(), Category, Name, "", Name, "", RenderStreamParameterType::Image);
            }
            else
            {
                UE_LOG(LogRenderStreamEditor, Log, TEXT("Exposed object property: %s"), *Name);
            }
        }
        else if (const FSoftObjectProperty* SoftObjectProperty = CastField<const FSoftObjectProperty>(Property))
        {
            const void* SoftObjectAddress = SoftObjectProperty->ContainerPtrToValuePtr<void>(Root);
            const FSoftObjectPtr& o = SoftObjectProperty->GetPropertyValue(SoftObjectAddress);
            FSoftObjectPath PropKey = o.ToSoftObjectPath();
            if (TSoftObjectPtr<USkeleton> Skeleton(PropKey); Skeleton.IsValid() || Skeleton.IsPending())
            {
                UE_LOG(LogRenderStreamEditor, Log, TEXT("Exposed skeleton property: %s"), *Name);
                CreateField(Parameters.Emplace_GetRef(), Category, Name, "", Name, "", RenderStreamParameterType::Skeleton);
            }
        }
        else if (const FTextProperty* TextProperty = CastField<const FTextProperty>(Property))
        {
            const FText v = TextProperty->GetPropertyValue_InContainer(Root);
            const FString s = v.ToString();
            UE_LOG(LogRenderStreamEditor, Log, TEXT("Exposed text property: %s is %s"), *Name, *s);
            CreateField(Parameters.Emplace_GetRef(), Category, Name, "", Name, "", RenderStreamParameterType::Text, s);
        }
        else if (const FArrayProperty* ArrayProperty = CastField<const FArrayProperty>(Property))
        {
            if (CastField<const FDoubleProperty>(ArrayProperty->Inner))
            {
                FScriptArrayHelper ArrayHelper(ArrayProperty, ArrayProperty->ContainerPtrToValuePtr<void>(Root));
                const uint32 nElements = ArrayHelper.Num();
                if (nElements == 0)
                {
                    UE_LOG(LogRenderStreamEditor, Warning, TEXT("Skipping float array property %s: array is empty - size the array in the editor before exposing it"), *Name);
                }
                else
                {
                    UE_LOG(LogRenderStreamEditor, Log, TEXT("Exposed float array property: %s with %u elements"), *Name, nElements);
                    const bool HasLimits = Property->HasMetaData("ClampMin") && Property->HasMetaData("ClampMax");
                    const float Min = HasLimits ? FCString::Atof(*Property->GetMetaData("ClampMin")) : -1;
                    const float Max = HasLimits ? FCString::Atof(*Property->GetMetaData("ClampMax")) : +1;
                    CreateField(Parameters.Emplace_GetRef(), Category, Name, "", Name, "", RenderStreamParameterType::Array, Min, Max, 0.001f, 0.f, nElements);
                }
            }
            else
            {
                UE_LOG(LogRenderStreamEditor, Warning, TEXT("Unsupported array inner type for property: %s"), *Name);
            }
        }
        else
        {
            UE_LOG(LogRenderStreamEditor, Log, TEXT("Unsupported exposed property: %s"), *Name);
        }
    }
}

void FetchLevelCaches(
    TMap<FSoftObjectPath, URenderStreamChannelCacheAsset*> const& LevelParams,
    TArray<const URenderStreamChannelCacheAsset*>& Levels,
    const URenderStreamChannelCacheAsset* Parent,
    bool needToFetchSublevels)
{
    Levels.Push(Parent);

    if (!needToFetchSublevels)
        return;

    for (FSoftObjectPath Path : Parent->SubLevels)
    {
        URenderStreamChannelCacheAsset* const* Cache = LevelParams.Find(Path);
        if (Cache != nullptr && !Levels.Contains(*Cache))
            FetchLevelCaches(LevelParams, Levels, *Cache, true);
    }
}

void GenerateScene(
    TMap<FSoftObjectPath, URenderStreamChannelCacheAsset*> const& LevelParams,
    RenderStreamLink::RemoteParameters& SceneParameters,
    const URenderStreamChannelCacheAsset* Cache)
{
    FString sceneName = Cache->GetName();
    SceneParameters.name = _strdup(TCHAR_TO_UTF8(*sceneName));

    const URenderStreamSettings* settings = GetDefault<URenderStreamSettings>();

    TArray<const URenderStreamChannelCacheAsset*> Levels;

    bool needToFetchSublevels = settings->SceneSelector == ERenderStreamSceneSelector::None;
    FetchLevelCaches(LevelParams, Levels, Cache, needToFetchSublevels);

    uint32_t nParams = 0;
    for (auto Level : Levels)
        nParams += Level->ExposedParams.Num();

    SceneParameters.nParameters = nParams;
    SceneParameters.parameters = static_cast<RenderStreamLink::RemoteParameter*>(
        malloc(nParams * sizeof(RenderStreamLink::RemoteParameter)));

    size_t offset = 0;
    for (auto Level : Levels)
    {
        ConvertFields(SceneParameters.parameters + offset, Level->ExposedParams);
        offset += Level->ExposedParams.Num();
    }

    UE_LOG(LogRenderStreamEditor, Log, TEXT("Generated schema for scene: %s"), UTF8_TO_TCHAR(SceneParameters.name));
}

bool TryGetCache(const FString LevelPath, URenderStreamChannelCacheAsset*& Cache)
{
    const FString PathName = CacheFolder + LevelPath;
    const FSoftObjectPath Path(PathName);
    Cache = Cast<URenderStreamChannelCacheAsset>(Path.TryLoad());
    return Cache != nullptr;
}

URenderStreamChannelCacheAsset* GetOrCreateCache(const FString& LevelPath)
{
    URenderStreamChannelCacheAsset* Cache = nullptr;
    if (!TryGetCache(LevelPath, Cache)) // Asset doesn't exists.
    {
        const FString PathName = CacheFolder + LevelPath;
        FString AssetName;
        if (!PathName.Split(TEXT("/"), nullptr, &AssetName, ESearchCase::CaseSensitive, ESearchDir::FromEnd))
        {
            AssetName = PathName;
        }

        UPackage* Package = FindPackage(nullptr, *PathName);
        if (!Package)
        {
            Package = CreatePackage(*PathName);
        }

        Package->FullyLoad();
        Cache = NewObject<URenderStreamChannelCacheAsset>(Package, FName(AssetName), RF_Public | RF_Standalone);
    }

    return Cache;
}

URenderStreamChannelCacheAsset* GetOrCreateCache(ULevel* Level)
{
    return GetOrCreateCache(Level->GetPackage()->GetPathName());
}

// Takes level package paths so caches can be checked out before their maps are loaded.
bool CheckOutLevelChannelCaches(const TArray<FString>& LevelPaths)
{
    TArray<UPackage*> Packages;
    for (const FString& LevelPath : LevelPaths)
    {
        URenderStreamChannelCacheAsset* Cache = GetOrCreateCache(LevelPath);
        UPackage* Package = Cache->GetPackage();
        Packages.Add(Package);
    }

    // Headless (commandlet) has no Slate, so the checkout dialog can't be built. The cache
    // assets are local project files; skip the prompt and let the save make them writable.
    if (IsRunningCommandlet())
        return true;

    TArray<UPackage*> checkedOutPackages;
    TArray<UPackage*> alreadyWriteablePackages;
    const bool checkoutNotCancelled = FEditorFileUtils::PromptToCheckoutPackages(false, Packages, &checkedOutPackages, &alreadyWriteablePackages);
	const bool allPackagesWriteable = Packages.Num() == checkedOutPackages.Num() + alreadyWriteablePackages.Num();

    return checkoutNotCancelled && allPackagesWriteable;
}

// Removes transient objects from the channel info in preparation to save the channel info into the cache
void SanitizeChannelInfo(FRenderStreamChannelInfo& ChannelInfo)
{
    ChannelInfo.PostProcessSettings.WeightedBlendables.Array.RemoveAll([](const FWeightedBlendable& Blendable)
    {
        return Blendable.Object && Blendable.Object->IsA<UMaterialInstanceDynamic>();
    });
}

URenderStreamChannelCacheAsset* UpdateLevelChannelCache(ULevel* Level)
{
    URenderStreamChannelCacheAsset* Cache = GetOrCreateCache(Level);

    // Update the Cache.
    const FString LevelPath = Level->GetPackage()->GetPathName();
    Cache->Level = LevelPath;
    Cache->PluginVersion = UTF8_TO_TCHAR(RS_PLUGIN_VERSION);
    Cache->Channels.Empty();
    Cache->ChannelInfoMap.Empty();
    Cache->ChannelToActors.Empty();
    Cache->ExposedParams.Empty();
    for (auto Actor : Level->Actors)
    {
        if (Actor)
        {
            TWeakObjectPtr<URenderStreamChannelDefinition> Definition = Actor->FindComponentByClass<URenderStreamChannelDefinition>();
            if (Definition.IsValid())
            {
                FString ChannelName = TCHAR_TO_UTF8(*(Definition->GetChannelName()));
                Cache->ChannelToActors.FindOrAdd(ChannelName).Add(Actor->GetName());
                Cache->Channels.Emplace(ChannelName);
                FRenderStreamChannelInfo channelInfo = FRenderStreamValidation::GetChannelInfo(Definition, Level);
                SanitizeChannelInfo(channelInfo);
                Cache->ChannelInfoMap.Emplace(ChannelName, channelInfo);
            }

            if (Actor->IsA<ARenderStreamBlueprint>())
            {
                GenerateParameters(Cache->ExposedParams, Actor);
            }
        }
    }
    
    const URenderStreamSettings* settings = GetDefault<URenderStreamSettings>();

    // We can only know the sublevels of the persistent level.
    if (Level->IsPersistentLevel())
    {
        Cache->SubLevels.Empty();
        
        // Sublevels are not loaded when SceneSelector is None so they shouldn't be added to the cache
        if (settings->SceneSelector != ERenderStreamSceneSelector::None)
        {
            for (ULevelStreaming* SubLevel : Level->GetWorld()->GetStreamingLevels())
            {
                if (auto WorldAsset = SubLevel->GetWorldAsset())
                {
                    Cache->SubLevels.Add(WorldAsset->GetPackage()->GetPathName());
                }
            }
        }
    }

    // Save the Cache.
    UPackage* Package = Cache->GetPackage();
    Package->MarkPackageDirty();
    FAssetRegistryModule::AssetCreated(Cache);
    const FString PackageFileName = FPackageName::LongPackageNameToFilename(CacheFolder + LevelPath, FPackageName::GetAssetPackageExtension());
    FSavePackageArgs args;
    args.TopLevelFlags = EObjectFlags::RF_Public | EObjectFlags::RF_Standalone;
    args.bSlowTask = false;
    args.bForceByteSwapping = true;

    const bool bSaved = UPackage::SavePackage(
        Package,
        Cache,
        *PackageFileName,
        args
    );

    if (!bSaved) {
        UE_LOG(LogRenderStreamEditor, Warning, TEXT("Failed to save cache for level: %s"), *LevelPath);
    }

    return Cache;
}

bool RemoveInvalidCacheEntries()
{
    TArray<URenderStreamChannelCacheAsset*> ChannelCaches;
    const auto ObjectLibrary = UObjectLibrary::CreateLibrary(URenderStreamChannelCacheAsset::StaticClass(), false, false);
    ObjectLibrary->LoadAssetsFromPath(CacheFolder);
    ObjectLibrary->GetObjects(ChannelCaches);

    TArray<FAssetData> Assets;
    const auto MapLibrary = UObjectLibrary::CreateLibrary(UWorld::StaticClass(), false, true);
    MapLibrary->LoadAssetDataFromPath(ContentFolder);
    MapLibrary->GetAssetDataList(Assets);

    TArray<UObject*> ObjectsToDelete;

    auto IsInvalidCacheAsset = [&Assets, &ObjectsToDelete](URenderStreamChannelCacheAsset* CacheAsset) {
        bool Invalid = false;

        FString CachedPath = CacheAsset->Level.ToString();
        auto MatchesCached = [&CachedPath](const FAssetData& Asset) {
            const FString PackageName = Asset.PackageName.ToString();
            return PackageName == CachedPath;
        };

        if (!Assets.FindByPredicate(MatchesCached))
            Invalid = true;

        if (Invalid)
            ObjectsToDelete.Add(CacheAsset);

        return Invalid;
    };

    const auto RemoveCount = ChannelCaches.RemoveAll(IsInvalidCacheAsset);
    if (RemoveCount > 0)
        ObjectTools::ForceDeleteObjects(ObjectsToDelete, false);

    return RemoveCount > 0;
}

// Levels already in the editor: the editor world's levels and its loaded streaming levels.
// These are always re-cached, since they may have just been edited.
TArray<ULevel*> GetLoadedEditorLevels()
{
    TArray<ULevel*> Levels;

    UWorld* World = GEditor->GetEditorWorldContext().World();
    for (ULevel* Level : World->GetLevels())
    {
        if (Level)
        {
            Levels.AddUnique(Level);
        }
    }

    for (const ULevelStreaming* StreamingLevel : World->GetStreamingLevels())
    {
        if (StreamingLevel->IsLevelLoaded())
        {
            if (ULevel* Level = StreamingLevel->GetLoadedLevel())
            {
                Levels.AddUnique(Level);
            }
        }
    }

    return Levels;
}

// A map's cache is up to date if this plugin version wrote it after the map was last saved.
bool IsCacheUpToDate(const FAssetData& MapAsset)
{
    URenderStreamChannelCacheAsset* Cache = nullptr;
    if (!TryGetCache(MapAsset.GetObjectPathString(), Cache))
        return false;

    if (Cache->PluginVersion != UTF8_TO_TCHAR(RS_PLUGIN_VERSION))
        return false;

    const FString MapFile = FPackageName::LongPackageNameToFilename(MapAsset.PackageName.ToString(), FPackageName::GetMapPackageExtension());
    const FString CacheFile = FPackageName::LongPackageNameToFilename(Cache->GetPackage()->GetName(), FPackageName::GetAssetPackageExtension());
    const FDateTime CacheTime = IFileManager::Get().GetTimeStamp(*CacheFile);
    return CacheTime != FDateTime::MinValue() && IFileManager::Get().GetTimeStamp(*MapFile) <= CacheTime;
}

// Maps on disk that aren't loaded in the editor and have no up-to-date cache.
TArray<FAssetData> GetMapsNeedingCache(const TArray<ULevel*>& LoadedLevels)
{
    TSet<FName> LoadedPackages;
    for (const ULevel* Level : LoadedLevels)
        LoadedPackages.Add(Level->GetPackage()->GetFName());

    TArray<FAssetData> LevelAssets;
    const auto LevelLibrary = UObjectLibrary::CreateLibrary(UWorld::StaticClass(), false, true);
    LevelLibrary->LoadAssetDataFromPath(ContentFolder);
    LevelLibrary->GetAssetDataList(LevelAssets);

    TArray<FAssetData> MapsToCache;
    for (const FAssetData& Asset : LevelAssets)
    {
        if (!LoadedPackages.Contains(Asset.PackageName) && !IsCacheUpToDate(Asset))
            MapsToCache.Add(Asset);
    }
    return MapsToCache;
}

TSet<FName> GetLoadedPackageNames()
{
    TSet<FName> Names;
    for (TObjectIterator<UPackage> It; It; ++It)
        Names.Add(It->GetFName());
    return Names;
}

// Unloads the content packages loaded since PackagesBefore was taken: the maps just cached
// and the assets they pulled in. Loaded assets are standalone in the editor, so garbage
// collection alone would keep all of them in memory.
void UnloadPackagesLoadedSince(const TSet<FName>& PackagesBefore)
{
    TArray<UPackage*> PackagesToUnload;
    for (TObjectIterator<UPackage> It; It; ++It)
    {
        UPackage* Package = *It;
        if (PackagesBefore.Contains(Package->GetFName()) || Package == GetTransientPackage() ||
            Package->HasAnyPackageFlags(PKG_CompiledIn) || Package->IsDirty())
        {
            continue;
        }

        // Keep the caches, which are read again to build the schema, and engine content.
        const FString Name = Package->GetName();
        if (Name.StartsWith(CacheFolder) || Name.StartsWith(TEXT("/Engine/")) || Name.StartsWith(TEXT("/Script/")) ||
            Name.StartsWith(TEXT("/Temp/")) || Name.StartsWith(TEXT("/Memory/")))
        {
            continue;
        }

        PackagesToUnload.Add(Package);
    }

    if (PackagesToUnload.Num() == 0)
        return;

    FText ErrorMessage;
    if (!UPackageTools::UnloadPackages(PackagesToUnload, ErrorMessage))
    {
        UE_LOG(LogRenderStreamEditor, Warning, TEXT("Failed to unload maps loaded for caching: %s"), *ErrorMessage.ToString());
    }
}

// Maps are cached in batches, and each batch is unloaded before the next is loaded. A batch
// ends once the maps loaded for it have used this fraction of the memory that was free when
// it started, on either the CPU or the GPU, so a batch holds many small maps or a few large ones.
constexpr double MapCacheMemoryBudgetFraction = 0.5;

// Upper bound on a batch, so a project of tiny maps still unloads now and then.
constexpr int32 MaxMapsPerCacheBatch = 64;

struct FCacheMemoryUsage
{
    int64 CpuUsed = 0;      // Committed memory of the editor process.
    int64 CpuAvailable = 0; // Memory that can still be committed.
    int64 GpuUsed = 0;      // Texture memory.
    int64 GpuTotal = -1;    // -1 if the RHI cannot report it.

    static FCacheMemoryUsage Get()
    {
        // Let textures loaded with the maps finish building and uploading, so their memory is counted.
        FAssetCompilingManager::Get().FinishAllCompilation();
        FlushRenderingCommands();

        FCacheMemoryUsage Usage;
        const FPlatformMemoryStats Stats = FPlatformMemory::GetStats();
        Usage.CpuUsed = Stats.UsedVirtual;
        Usage.CpuAvailable = Stats.AvailableVirtual;

        FTextureMemoryStats TextureStats;
        RHIGetTextureMemoryStats(TextureStats);
        Usage.GpuUsed = TextureStats.StreamingMemorySize + TextureStats.NonStreamingMemorySize;
        if (TextureStats.AreHardwareStatsValid())
            Usage.GpuTotal = TextureStats.GetTotalDeviceWorkingMemory();
        return Usage;
    }
};

struct FCacheBatchBudget
{
    FCacheMemoryUsage Start;
    int64 CpuBudget = 0;
    int64 GpuBudget = 0; // 0 if GPU memory is unknown.

    FCacheBatchBudget()
        : Start(FCacheMemoryUsage::Get())
    {
        CpuBudget = int64(Start.CpuAvailable * MapCacheMemoryBudgetFraction);
        if (Start.GpuTotal > 0)
            GpuBudget = int64(FMath::Max<int64>(Start.GpuTotal - Start.GpuUsed, 0) * MapCacheMemoryBudgetFraction);
    }

    bool IsSpent(const FCacheMemoryUsage& Now) const
    {
        return Now.CpuUsed - Start.CpuUsed >= CpuBudget ||
            (Start.GpuTotal > 0 && Now.GpuUsed - Start.GpuUsed >= GpuBudget);
    }
};

void UpdateChannelCache()
{
    RemoveInvalidCacheEntries();

    const TArray<ULevel*> LoadedLevels = GetLoadedEditorLevels();
    const TArray<FAssetData> MapsToCache = GetMapsNeedingCache(LoadedLevels);

    // Check out every cache up front, so source control prompts once rather than per batch.
    TArray<FString> LevelPaths;
    for (const ULevel* Level : LoadedLevels)
        LevelPaths.Add(Level->GetPackage()->GetPathName());
    for (const FAssetData& Map : MapsToCache)
        LevelPaths.Add(Map.PackageName.ToString());

    if (!CheckOutLevelChannelCaches(LevelPaths))
    {
		UE_LOG(LogRenderStreamEditor, Error, TEXT("Failed to check out level cache files. The RenderStream schema will not be updated!"));
        return;
    }

    for (ULevel* Level : LoadedLevels)
    {
		UE_LOG(LogRenderStreamEditor, Verbose, TEXT("Caching level: %s"), *Level->GetFullName());
        UpdateLevelChannelCache(Level);
    }

    if (MapsToCache.Num() > 0)
    {
        UE_LOG(LogRenderStreamEditor, Log, TEXT("Caching %d maps with no up-to-date cache, in batches sized to the free memory."), MapsToCache.Num());
    }

    constexpr int64 MB = 1024 * 1024;
    int32 Next = 0;
    while (Next < MapsToCache.Num())
    {
        const TSet<FName> PackagesBefore = GetLoadedPackageNames();
        const FCacheBatchBudget Budget;
        FCacheMemoryUsage Now = Budget.Start;

        const int32 BatchStart = Next;
        while (Next < MapsToCache.Num() && Next - BatchStart < MaxMapsPerCacheBatch)
        {
            const FAssetData& Asset = MapsToCache[Next++];
            UWorld* World = Cast<UWorld>(Asset.FastGetAsset(true));
            // Use PersistentLevel (serialized) rather than GetLevel(0): the Levels array is
            // transient and only populated once a world is initialized, so a world loaded
            // headless (commandlet) has GetNumLevels() == 0 even though PersistentLevel is valid.
            if (World != nullptr && World->PersistentLevel != nullptr)
            {
				UE_LOG(LogRenderStreamEditor, Verbose, TEXT("Caching level: %s"), *World->PersistentLevel->GetFullName());
                UpdateLevelChannelCache(World->PersistentLevel);
            }
            else
            {
				UE_LOG(LogRenderStreamEditor, Error, TEXT("Failed to load level: %s. Open and re-save this level to attempt fixing the issue."), *Asset.GetFullName());
            }

            Now = FCacheMemoryUsage::Get();
            if (Budget.IsSpent(Now))
                break;
        }

        UE_LOG(LogRenderStreamEditor, Log, TEXT("Cached maps %d-%d of %d. Batch used %lld MB of %lld MB CPU budget, %lld MB of %lld MB GPU budget."),
            BatchStart + 1, Next, MapsToCache.Num(),
            (Now.CpuUsed - Budget.Start.CpuUsed) / MB, Budget.CpuBudget / MB,
            (Now.GpuUsed - Budget.Start.GpuUsed) / MB, Budget.GpuBudget / MB);

        UnloadPackagesLoadedSince(PackagesBefore);
    }
}

URenderStreamChannelCacheAsset* GetDefaultMapCache()
{
    const FString DefaultMap = UGameMapsSettings::GetGameDefaultMap();
    URenderStreamChannelCacheAsset* Cache = nullptr;
    TryGetCache(DefaultMap, Cache);
    // This should never be the case because we will have already generated all the caches for the levels previously.
    if (!Cache)
    {
        const FSoftObjectPath Path(DefaultMap);
        ULevel* Level = Cast<ULevel>(Path.TryLoad());
        if (Level)
            Cache = UpdateLevelChannelCache(Level);
    }

    return Cache;
}

void FRenderStreamEditorModule::RunValidation(const TArray<URenderStreamChannelCacheAsset*> Caches)
{
    FMessageLogModule& MessageLogModule = FModuleManager::LoadModuleChecked<FMessageLogModule>("MessageLog");
    TSharedPtr<IMessageLogListing> RSVLog = MessageLogModule.GetLogListing("RenderStreamValidation");
    if (RSVLog)
        RSVLog->ClearMessages();
    FRenderStreamValidation::RunValidation(Caches);
}

void FRenderStreamEditorModule::GenerateAssetMetadata()
{
    // Check the installed d3 version first.
    if (!RenderStreamLink::instance().IsSchemaGenerationSupported())
    {
        const FString msg = FString::Printf(
            TEXT("Cannot generate RenderStream schema: the installed d3 version is unsupported or could not be determined. Schema generation requires d3 r%d.%d.%d or newer."),
            MIN_D3_VERSION_MAJOR, MIN_D3_VERSION_MINOR, MIN_D3_VERSION_PATCH);
        UE_LOG(LogRenderStreamEditor, Error, TEXT("%s"), *msg);
        if (GEngine)
            GEngine->AddOnScreenDebugMessage(-1, 20.f, FColor::Red, msg);
        return;
    }

    if (!RenderStreamLink::instance().isAvailable())
    {
        UE_LOG(LogRenderStreamEditor, Warning, TEXT("RenderStreamLink unavailable, skipped GenerateAssetMetadata"));
        return;
    }

    const URenderStreamSettings* settings = GetDefault<URenderStreamSettings>();

    // Update currently loaded levels
    UpdateChannelCache();

    TArray<URenderStreamChannelCacheAsset*> ChannelCaches;
    auto ObjectLibrary = UObjectLibrary::CreateLibrary(URenderStreamChannelCacheAsset::StaticClass(), false, false);
    ObjectLibrary->LoadAssetsFromPath(CacheFolder);
    ObjectLibrary->GetObjects(ChannelCaches);

    TArray<FAssetData> CachesForDelete;
    std::set<std::string> Channels;
    TMap<FSoftObjectPath, URenderStreamChannelCacheAsset*> LevelParams;
    for (size_t i = 0; i < ChannelCaches.Num(); ++i)
    {
        URenderStreamChannelCacheAsset* Cache = ChannelCaches[i];
        const auto PathName = Cache->Level.GetAssetPath();
        if (FPackageName::DoesPackageExist(PathName.ToString()))
        {
            for (const FString& Channel : Cache->Channels)
            {
                Channels.emplace(TCHAR_TO_ANSI(*Channel));
            }

            LevelParams.Add(Cache->Level) = Cache;
        }
        else
        {
            // Remove them so we don't process deleted caches.
            CachesForDelete.Add(Cache->GetPackage());
            ChannelCaches.RemoveAt(i);
            --i;
        }
    }

    RenderStreamLink::ScopedSchema Schema;
    Schema.schema.engineName = _strdup(EPIC_PRODUCT_NAME);
    Schema.schema.engineVersion = _strdup(TCHAR_TO_UTF8(ENGINE_VERSION_STRING));
    Schema.schema.pluginVersion = _strdup(RS_PLUGIN_VERSION);
    Schema.schema.info = _strdup(TCHAR_TO_UTF8(*GetDefault<UGeneralProjectSettings>()->Description));
    Schema.schema.workingColourSpace = RenderStreamLink::GetWorkingColourSpace();
    Schema.schema.channels.nChannels = uint32_t(Channels.size());
    Schema.schema.channels.channels = static_cast<const char**>(malloc(Schema.schema.channels.nChannels * sizeof(const char*)));
    auto It = Channels.begin();
    for (size_t i = 0; i < Schema.schema.channels.nChannels && It != Channels.end(); ++i, ++It)
        Schema.schema.channels.channels[i] = _strdup(It->c_str());

    UWorld* World = GEditor->GetEditorWorldContext().World();

    static const FString defaultMapErrMsg = "!!!ERROR: Unable to set default map. Ensure that Game Default Map is valid and \nhas been opened at least once in the Unreal Editor, or use the Maps scene selector. This is not a bug.";

    switch (settings->SceneSelector)
    {
    case ERenderStreamSceneSelector::None:
    {
        URenderStreamChannelCacheAsset* MainMap = GetDefaultMapCache();
        if (MainMap)
        {
            TArray<URenderStreamChannelCacheAsset*> SubLevels;
            for (FSoftObjectPath Path : MainMap->SubLevels)
            {
                URenderStreamChannelCacheAsset** Cache = LevelParams.Find(Path);
                if (Cache != nullptr)
                    SubLevels.Add(*Cache);
            }

            Schema.schema.scenes.nScenes = 1;
            Schema.schema.scenes.scenes = static_cast<RenderStreamLink::RemoteParameters*>(
                malloc(Schema.schema.scenes.nScenes * sizeof(RenderStreamLink::RemoteParameters)));
            RenderStreamLink::RemoteParameters* SceneParameters = Schema.schema.scenes.scenes;
            GenerateScene(LevelParams, *SceneParameters++, MainMap);
        }
        else
        {
            UE_LOG(LogRenderStreamEditor, Error, TEXT("%s"), *defaultMapErrMsg);
            GEngine->AddOnScreenDebugMessage(-1, 20.f, FColor::Red, defaultMapErrMsg);
        }

        break;
    }

    case ERenderStreamSceneSelector::StreamingLevels:
    {
        URenderStreamChannelCacheAsset* MainMap = GetDefaultMapCache();
        if (MainMap)
        {
            Schema.schema.scenes.nScenes = 1 + MainMap->SubLevels.Num();
            Schema.schema.scenes.scenes = static_cast<RenderStreamLink::RemoteParameters*>(
                malloc(Schema.schema.scenes.nScenes * sizeof(RenderStreamLink::RemoteParameters)));
            RenderStreamLink::RemoteParameters* SceneParameters = Schema.schema.scenes.scenes;

            GenerateScene(LevelParams, *SceneParameters++, MainMap);
            for (FSoftObjectPath Path : MainMap->SubLevels)
            {
                URenderStreamChannelCacheAsset** Cache = LevelParams.Find(Path);
                if (Cache != nullptr)
                    GenerateScene(LevelParams, *SceneParameters++, *Cache);
            }

            // Scene 0 is the persistent level
            Schema.schema.defaultSceneIndex = 0;
        }
        else
        {
            UE_LOG(LogRenderStreamEditor, Error, TEXT("%s"), *defaultMapErrMsg);
            GEngine->AddOnScreenDebugMessage(-1, 20.f, FColor::Red, defaultMapErrMsg);
        }

        break;
    }

    case ERenderStreamSceneSelector::Maps:
    {
        // If the project's packaging settings specify an explicit list of maps to include in the
        // packaged build, only save those maps to the schema. Otherwise save every map we cached.
        const UProjectPackagingSettings* PackagingSettings = GetDefault<UProjectPackagingSettings>();
        const bool bUseExplicitMapList = PackagingSettings && PackagingSettings->MapsToCook.Num() > 0;

        TSet<FString> PackagedMaps;
        if (bUseExplicitMapList)
        {
            for (const FFilePath& Map : PackagingSettings->MapsToCook)
                PackagedMaps.Add(Map.FilePath);
        }

        TArray<const URenderStreamChannelCacheAsset*> MapsToSave;
        for (const URenderStreamChannelCacheAsset* Cache : ChannelCaches)
        {
            if (!bUseExplicitMapList || PackagedMaps.Contains(Cache->Level.GetLongPackageName()))
                MapsToSave.Add(Cache);
        }

        if (bUseExplicitMapList)
            UE_LOG(LogRenderStreamEditor, Log, TEXT("Saving %d of %d maps to the schema, filtered by the packaging settings map list."), MapsToSave.Num(), ChannelCaches.Num());

        Schema.schema.scenes.nScenes = MapsToSave.Num();
        Schema.schema.scenes.scenes = static_cast<RenderStreamLink::RemoteParameters*>(malloc(Schema.schema.scenes.nScenes * sizeof(RenderStreamLink::RemoteParameters)));
        RenderStreamLink::RemoteParameters* SceneParameters = Schema.schema.scenes.scenes;

        for (const URenderStreamChannelCacheAsset* Cache : MapsToSave)
        {
            GenerateScene(LevelParams, *SceneParameters++, Cache);
        }

        break;
    }
    }

    const FString projectName = FPaths::GetBaseFilename(FPaths::GetProjectFilePath()).ToLower();
    const FString fullSchemaJsonFileDir = FPaths::ProjectDir() + "rs_" + projectName + ".json";
    bool fileIsCheckedOut = false;

    // Only query revision control when it is actually enabled; QueryFileState logs an error
    // otherwise (e.g. during a headless bake with no source control provider).
    if (SourceControlHelpers::IsEnabled())
    {
        const FSourceControlState shemeSCState = SourceControlHelpers::QueryFileState(fullSchemaJsonFileDir);
        if (FPaths::FileExists(fullSchemaJsonFileDir) && shemeSCState.bIsAdded)
            fileIsCheckedOut = SourceControlHelpers::CheckOutFile(fullSchemaJsonFileDir);
    }

    if (SourceControlHelpers::IsEnabled() && !fileIsCheckedOut)
        UE_LOG(LogRenderStreamEditor, Error, TEXT("Schema file failed to check out."));

    if (RenderStreamLink::instance().rs_saveSchema(TCHAR_TO_UTF8(*FPaths::GetProjectFilePath()), &Schema.schema) != RenderStreamLink::RS_ERROR_SUCCESS)
    {
        UE_LOG(LogRenderStreamEditor, Error, TEXT("Failed to save schema"));
    }

    RunValidation(ChannelCaches);

    ObjectLibrary->ClearLoaded();
    DeleteCaches(CachesForDelete);
}

FString FRenderStreamEditorModule::GetSelectedOutputFolder()
{
    FString selectedFolder;

    // Let the user choose where to package the project
    IDesktopPlatform* desktopPlatform = FDesktopPlatformModule::Get();

    if (desktopPlatform)
    {
        const void* parentWindowHandle = FSlateApplication::Get().FindBestParentWindowHandleForDialogs(nullptr);
        bool bFolderSelected = desktopPlatform->OpenDirectoryDialog(
            parentWindowHandle,
            TEXT("Select Output Folder"),
            TEXT("C:/"),
            selectedFolder
        );

        if (bFolderSelected)
        {
            UE_LOG(LogTemp, Log, TEXT("Selected folder: %s"), *selectedFolder);
            return selectedFolder;
        }
        else
        {
            UE_LOG(LogTemp, Warning, TEXT("No folder selected."));
        }
    }

    return FString();
}

// When launching a workload d3 passes these settings as command-line config overrides
// Shipping builds don't allow this so we need to write them to somewhere the packaged project will read
static const TCHAR* const ShippingConfig =
    LINE_TERMINATOR
    TEXT("; Written by the RenderStream plugin during packaging and removed afterwards.") LINE_TERMINATOR
    TEXT("; Safe to delete if a package was interrupted.") LINE_TERMINATOR
    LINE_TERMINATOR
    TEXT("[/Script/Engine.Engine]") LINE_TERMINATOR
    TEXT("GameEngine=/Script/DisplayCluster.DisplayClusterGameEngine") LINE_TERMINATOR
    TEXT("GameViewportClientClassName=/Script/RenderStream.RenderStreamViewportClient") LINE_TERMINATOR
    LINE_TERMINATOR
    TEXT("[SystemSettings]") LINE_TERMINATOR
    TEXT("rhi.UseSubmissionThread=0") LINE_TERMINATOR;

// The platform config rather than DefaultEngine.ini
// It usually doesn't exist, so restoring is usually just deleting it
FString FRenderStreamEditorModule::ShippingConfigPath() const
{
    return FPaths::ConvertRelativePathToFull(FPaths::ProjectConfigDir() / TEXT("Windows/WindowsEngine.ini"));
}

// Puts the settings in the project for the duration of packaging
class FShippingConfig
{
public:
    explicit FShippingConfig(const FString& Path)
        : m_path(Path)
        , m_existed(FPaths::FileExists(m_path))
    {
        if (m_existed)
        {
            if (!FFileHelper::LoadFileToArray(m_original, *m_path))
            {
                UE_LOG(LogRenderStreamEditor, Error, TEXT("Could not read %s, aborting packaging."), *m_path);
                return;
            }

            if (SourceControlHelpers::IsEnabled())
            {
                const FSourceControlState state = SourceControlHelpers::QueryFileState(m_path);
                if (state.bIsSourceControlled && !state.bIsCheckedOut && !SourceControlHelpers::CheckOutFile(m_path))
                    UE_LOG(LogRenderStreamEditor, Error, TEXT("%s failed to check out."), *m_path);
            }
        }

        m_valid = FFileHelper::SaveStringToFile(ShippingConfig, *m_path, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM,
            &IFileManager::Get(), m_existed ? FILEWRITE_Append : FILEWRITE_None);

        if (!m_valid)
            UE_LOG(LogRenderStreamEditor, Error, TEXT("Failed to write %s, aborting packaging."), *m_path);
    }

    ~FShippingConfig()
    {
        if (!m_valid)
            return;

        if (!m_existed)
        {
            IFileManager::Get().Delete(*m_path);
            return;
        }

        if (!FFileHelper::SaveArrayToFile(m_original, *m_path))
        {
            UE_LOG(LogRenderStreamEditor, Error, TEXT("Failed to restore %s. Remove the RenderStream settings at the end of it by hand."), *m_path);
            return;
        }

        if (SourceControlHelpers::IsEnabled())
            SourceControlHelpers::RevertUnchangedFile(m_path, true);
    }

    FShippingConfig(const FShippingConfig&) = delete;
    FShippingConfig& operator=(const FShippingConfig&) = delete;

    bool IsValid() const { return m_valid; }

private:
    FString m_path;
    TArray<uint8> m_original;
    bool m_existed = false;
    bool m_valid = false;
};

// A package interrupted by a crash doesn't restore the settings 
// An exact match means the file is ours and can be safely removed
void FRenderStreamEditorModule::RemoveStaleShippingConfig()
{
    // UAT cooks in an editor process, which would otherwise delete the config packaging just wrote
    if (IsRunningCommandlet())
        return;

    FString existing;
    if (FFileHelper::LoadFileToString(existing, *ShippingConfigPath()) && existing == ShippingConfig)
    {
        UE_LOG(LogRenderStreamEditor, Warning, TEXT("%s was left behind by an interrupted package, removing it."), *ShippingConfigPath());
        IFileManager::Get().Delete(*ShippingConfigPath());
    }
}

namespace RenderStreamPackaging
{
    bool WriteGeneratedFile(const FString& Path, const FString& Contents, TArray<FString>& OutCreated)
    {
        if (!FFileHelper::SaveStringToFile(Contents, *Path, FFileHelper::EEncodingOptions::AutoDetect))
        {
            UE_LOG(LogRenderStreamEditor, Error, TEXT("Failed to write %s"), *Path);
            return false;
        }

        OutCreated.Add(Path);
        UE_LOG(LogRenderStreamEditor, Log, TEXT("Generated %s"), *Path);
        return true;
    }

    // A Blueprint-only project has no build target, so UAT packages it content-only
    // Game targets are monolithic, so giving the project a target and compiling it is the only way to get the plugin
    bool EnsureBuildTarget(const FString& ProjectName)
    {
        const FString sourceDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir() / TEXT("Source"));

        TArray<FString> existingTargets;
        IFileManager::Get().FindFiles(existingTargets, *(sourceDir / TEXT("*.Target.cs")), true, false);
        if (existingTargets.Num() > 0)
            return true;

        UE_LOG(LogRenderStreamEditor, Log, TEXT("%s has no build target, so packaging it would produce no binary. Generating a minimal game module."), *ProjectName);

        const FString moduleDir = sourceDir / ProjectName;

        // Setting up the minimal needed for it to be valid
        // Following what they look like when UE generates them in the editor
        const FString targetCs = FString::Printf(
            TEXT("using UnrealBuildTool;") LINE_TERMINATOR
            LINE_TERMINATOR
            TEXT("public class %sTarget : TargetRules") LINE_TERMINATOR
            TEXT("{") LINE_TERMINATOR
            TEXT("    public %sTarget(TargetInfo Target) : base(Target)") LINE_TERMINATOR
            TEXT("    {") LINE_TERMINATOR
            TEXT("        Type = TargetType.Game;") LINE_TERMINATOR
            TEXT("        DefaultBuildSettings = BuildSettingsVersion.Latest;") LINE_TERMINATOR
            TEXT("        ExtraModuleNames.Add(\"%s\");") LINE_TERMINATOR
            TEXT("    }") LINE_TERMINATOR
            TEXT("}") LINE_TERMINATOR,
            *ProjectName, *ProjectName, *ProjectName);

        const FString editorTargetCs = FString::Printf(
            TEXT("using UnrealBuildTool;") LINE_TERMINATOR
            LINE_TERMINATOR
            TEXT("public class %sEditorTarget : TargetRules") LINE_TERMINATOR
            TEXT("{") LINE_TERMINATOR
            TEXT("    public %sEditorTarget(TargetInfo Target) : base(Target)") LINE_TERMINATOR
            TEXT("    {") LINE_TERMINATOR
            TEXT("        Type = TargetType.Editor;") LINE_TERMINATOR
            TEXT("        DefaultBuildSettings = BuildSettingsVersion.Latest;") LINE_TERMINATOR
            TEXT("        ExtraModuleNames.Add(\"%s\");") LINE_TERMINATOR
            TEXT("    }") LINE_TERMINATOR
            TEXT("}") LINE_TERMINATOR,
            *ProjectName, *ProjectName, *ProjectName);

        const FString buildCs = FString::Printf(
            TEXT("using UnrealBuildTool;") LINE_TERMINATOR
            LINE_TERMINATOR
            TEXT("public class %s : ModuleRules") LINE_TERMINATOR
            TEXT("{") LINE_TERMINATOR
            TEXT("    public %s(ReadOnlyTargetRules Target) : base(Target)") LINE_TERMINATOR
            TEXT("    {") LINE_TERMINATOR
            TEXT("        PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;") LINE_TERMINATOR
            TEXT("        PublicDependencyModuleNames.AddRange(new string[] { \"Core\", \"CoreUObject\", \"Engine\", \"InputCore\" });") LINE_TERMINATOR
            TEXT("    }") LINE_TERMINATOR
            TEXT("}") LINE_TERMINATOR,
            *ProjectName, *ProjectName);

        const FString moduleH =
            TEXT("#pragma once") LINE_TERMINATOR
            LINE_TERMINATOR
            TEXT("#include \"CoreMinimal.h\"") LINE_TERMINATOR;

        const FString moduleCpp = FString::Printf(
            TEXT("#include \"%s.h\"") LINE_TERMINATOR
            TEXT("#include \"Modules/ModuleManager.h\"") LINE_TERMINATOR
            LINE_TERMINATOR
            TEXT("IMPLEMENT_PRIMARY_GAME_MODULE(FDefaultGameModuleImpl, %s, \"%s\");") LINE_TERMINATOR,
            *ProjectName, *ProjectName, *ProjectName);
        
        // Normally when generating the source files, the engine will also write the module as an entry in the .uproject file
        // However if we do this right before packaging, it fails because it tries to open the module dll which doesn't exist
        // If it was included then we would need to rebuild the project before packaging to ensure all the module dlls are accounted for
        // We still need to generate a module for the build target but excluding it from .uproject means we don't need to worry about building it
        TArray<FString> created;
        const bool wroteAll =
            WriteGeneratedFile(sourceDir / FString::Printf(TEXT("%s.Target.cs"), *ProjectName), targetCs, created)
            && WriteGeneratedFile(sourceDir / FString::Printf(TEXT("%sEditor.Target.cs"), *ProjectName), editorTargetCs, created)
            && WriteGeneratedFile(moduleDir / FString::Printf(TEXT("%s.Build.cs"), *ProjectName), buildCs, created)
            && WriteGeneratedFile(moduleDir / FString::Printf(TEXT("%s.h"), *ProjectName), moduleH, created)
            && WriteGeneratedFile(moduleDir / FString::Printf(TEXT("%s.cpp"), *ProjectName), moduleCpp, created);

        if (!wroteAll)
        {
            for (const FString& path : created)
                IFileManager::Get().Delete(*path);

            return false;
        }

        if (SourceControlHelpers::IsEnabled())
            SourceControlHelpers::MarkFilesForAdd(created, true);

        return true;
    }
}

void FRenderStreamEditorModule::RunPackageAndCopy(const TCHAR* BuildConfiguration)
{
    FString uatPath = FPaths::ConvertRelativePathToFull(FPaths::EngineDir() / TEXT("Build/BatchFiles/RunUAT.bat"));
    FString projectPath = FPaths::ConvertRelativePathToFull(FPaths::GetProjectFilePath());
    FString projectName = FApp::GetProjectName();
    FString enginePath = FPaths::ConvertRelativePathToFull(FPaths::EngineDir() / TEXT("Binaries/Win64/UnrealEditor.exe"));

    FString outputFolder = GetSelectedOutputFolder();

    if(outputFolder == FString())
        return;

    if (!RenderStreamPackaging::EnsureBuildTarget(projectName))
    {
        UE_LOG(LogRenderStreamEditor, Error, TEXT("Aborting packaging, the project has no build target and one could not be generated."));
        return;
    }

    // Only Shipping needs the settings baked in
    TOptional<FShippingConfig> shippingConfig;
    if (FCString::Strcmp(BuildConfiguration, TEXT("Shipping")) == 0)
    {
        shippingConfig.Emplace(ShippingConfigPath());
        if (!shippingConfig->IsValid())
            return;
    }

    FString arguments = FString::Printf(TEXT("Turnkey -command=VerifySdk -platform=Win64 -UpdateIfNeeded \
        BuildCookRun -nop4 -utf8output -nocompileeditor -skipbuildeditor -cook -project=\"%s\" -target=%s -unrealexe=\"%s\" \
        -platform=Win64 -installed -stage -archive -package -build -pak -iostore -compressed -prereqs \
        -archivedirectory=\"%s\" -clientconfig=%s -nocompile -nocompileuat -NoBootstrapExe"),
        *projectPath,
        *projectName,
        *enginePath,
        *outputFolder,
        BuildConfiguration);

    FString errorOut;
    int32 ReturnCode = 0;
    UE_LOG(LogTemp, Log, TEXT("Packaging started..."));
    bool bSuccess = FPlatformProcess::ExecProcess(*uatPath, *arguments, &ReturnCode, &errorOut, nullptr);
    UE_LOG(LogTemp, Log, TEXT("Packaging complete..."));

    if (bSuccess && ReturnCode == 0)
    {
        // Need to copy metadata over to new .exe location
        FString filename = FString::Printf(TEXT("rs_%s.json"), FApp::GetProjectName());
        FString source = FPaths::ProjectDir() / filename;
        FString destination = outputFolder / FString::Printf(TEXT("Windows/%s/Binaries/Win64/%s"), FApp::GetProjectName(), *filename);

        // Need to delete if exists because IPlatformFile::CopyFile will fail otherwise
        if (FPaths::FileExists(destination))
        {
            IFileManager::Get().Delete(*destination);
        }

        IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
        bool copySuccess = PlatformFile.CopyFile(*destination, *source);

        if (!copySuccess)
        {
            UE_LOG(LogTemp, Log, TEXT("Failed to copy the meatadata over!"));
        }

        // UAT suffixes the exe with the build configuration, which needs removing to match the json
        // Development is the default config so it doesn't get a suffix
        const FString binariesDir = outputFolder / FString::Printf(TEXT("Windows/%s/Binaries/Win64"), *projectName);
        const FString undecoratedExe = binariesDir / FString::Printf(TEXT("%s.exe"), *projectName);

        const FString decoratedExe = binariesDir / FString::Printf(TEXT("%s-Win64-%s.exe"), *projectName, BuildConfiguration);
        if (FPaths::FileExists(decoratedExe))
        {
            if (FPaths::FileExists(undecoratedExe))
                UE_LOG(LogRenderStreamEditor, Log, TEXT("Replacing existing %s"), *undecoratedExe);

            if (IFileManager::Get().Move(*undecoratedExe, *decoratedExe))
            {
                UE_LOG(LogRenderStreamEditor, Log, TEXT("Renamed %s to %s"), *decoratedExe, *undecoratedExe);
            }
            else
            {
                UE_LOG(LogRenderStreamEditor, Error, TEXT("Failed to rename %s to %s"), *decoratedExe, *undecoratedExe);

                // Delete old exe
                if (FPaths::FileExists(undecoratedExe) && !IFileManager::Get().Delete(*undecoratedExe))
                    UE_LOG(LogRenderStreamEditor, Error, TEXT("Failed to delete stale %s"), *undecoratedExe);
            }
        }
        else if (!FPaths::FileExists(undecoratedExe))
        {
            UE_LOG(LogRenderStreamEditor, Error, TEXT("Neither %s nor %s was found, d3 will not be able to launch this build."), *decoratedExe, *undecoratedExe);
        }
    }
    else
    {
        UE_LOG(LogTemp, Error, TEXT("UAT proccess failed with return code %d: %s"), ReturnCode, *errorOut);
    }
}

void FRenderStreamEditorModule::RegisterToolBarButton()
{
    // Set current object as owner
    FToolMenuOwnerScoped OwnerScoped(this);

    RegisterStyleSet();

    // Will be added as an icon in the toolbar
    UToolMenu* ToolbarMenu = UToolMenus::Get()->ExtendMenu("LevelEditor.LevelEditorToolBar.ModesToolBar");
    FToolMenuSection& ToolbarSection = ToolbarMenu->FindOrAddSection("File");

    ToolbarSection.AddEntry(FToolMenuEntry::InitComboButton(
        TEXT("Package For RenderStream"),
        FToolUIActionChoice(),
        FNewToolMenuChoice(FNewToolMenuDelegate::CreateLambda([this](UToolMenu* InMenu)
        {
            FToolMenuSection& section = InMenu->AddSection(TEXT("RenderStreamPackaging"), INVTEXT("Build Configuration"));

            for (const TCHAR* buildConfiguration : PackagingConfigurations)
            {
                section.AddMenuEntry(
                    FName(buildConfiguration),
                    FText::Format(INVTEXT("Build {0}"), FText::FromString(buildConfiguration)),
                    FText::Format(INVTEXT("Build and package the project as a {0} build that can be used with RenderStream."), FText::FromString(buildConfiguration)),
                    FSlateIcon(),
                    FUIAction(FExecuteAction::CreateLambda([this, buildConfiguration]()
                    {
                        FRenderStreamEditorModule::RunPackageAndCopy(buildConfiguration);
                    }))
                );
            }
        })),
        INVTEXT("Package For RenderStream"),
        INVTEXT("Will build and package the project into an exe that can be used with RenderStream."),
        FSlateIcon(RenderStreamStyleSetName, PackageForRenderStreamIconName)
    ));
}

void FRenderStreamEditorModule::RegisterSaveCommandOverrides()
{
    FLevelEditorModule* LevelEditorModule = FModuleManager::GetModulePtr<FLevelEditorModule>("LevelEditor");
    if (!LevelEditorModule)
        return;

    const TSharedRef<FUICommandList> CommandList = LevelEditorModule->GetGlobalLevelEditorActions();

    auto WrapSaveCommand = [this, &CommandList](const TSharedPtr<FUICommandInfo>& Command)
    {
        if (!Command.IsValid())
            return;

        const FUIAction* ExistingAction = CommandList->GetActionForCommand(Command);
        if (!ExistingAction)
            return;

        // Keep the original so ShutdownModule can restore it; the global command list outlives this module.
        OriginalSaveActions.Emplace(Command, *ExistingAction);

        // Copy the existing action so we preserve CanExecute/visibility, then chain schema regeneration
        FUIAction WrappedAction = *ExistingAction;
        const FExecuteAction OriginalExecute = WrappedAction.ExecuteAction;
        WrappedAction.ExecuteAction = FExecuteAction::CreateLambda([this, OriginalExecute]()
        {
            if (OriginalExecute.IsBound())
                OriginalExecute.Execute();

            // Mark dirty so OnBeginFrame regenerates next tick, regardless of whether a package was written.
            DirtyAssetMetadata = true;
        });

        CommandList->MapAction(Command, WrappedAction);
    };

    WrapSaveCommand(FLevelEditorCommands::Get().Save);
    WrapSaveCommand(FLevelEditorCommands::Get().SaveAllLevels);
}

void FRenderStreamEditorModule::RestoreSaveCommandOverrides()
{
    FLevelEditorModule* LevelEditorModule = FModuleManager::GetModulePtr<FLevelEditorModule>("LevelEditor");
    if (LevelEditorModule)
    {
        const TSharedRef<FUICommandList> CommandList = LevelEditorModule->GetGlobalLevelEditorActions();
        for (const TPair<TSharedPtr<FUICommandInfo>, FUIAction>& Original : OriginalSaveActions)
        {
            if (Original.Key.IsValid())
                CommandList->MapAction(Original.Key, Original.Value);
        }
    }

    OriginalSaveActions.Empty();
}

void FRenderStreamEditorModule::OnPostSaveWorldContext(UWorld* World, FObjectPostSaveContext Context)
{
    if (Context.SaveSucceeded())
        DirtyAssetMetadata = true;
}

void FRenderStreamEditorModule::OnPostSaveWorld(UWorld* World)
{
    DirtyAssetMetadata = true;
}

void FRenderStreamEditorModule::OnAssetsDeleted(const TArray<UClass*>& DeletedAssetClasses)
{
    if (DeletedAssetClasses.Contains(UWorld::StaticClass()))
        DirtyAssetMetadata = true;
}

void FRenderStreamEditorModule::OnBeginFrame()
{
    // We have to generate the metadata here because renaming a level does not trigger assets deleted
    // and the old level is still around when OnPostSaveWorld is triggered, remove this once fixed by Epic.
    if (DirtyAssetMetadata)
    {
        GenerateAssetMetadata();
        DirtyAssetMetadata = false;
    }
}

void FRenderStreamEditorModule::OnPostEngineInit()
{
    RegisterSettings();
}

void FRenderStreamEditorModule::OnObjectPostEditChange(UObject* Object, FPropertyChangedEvent& PropertyChangedEvent)
{
    if (Object && Object->HasAnyFlags(RF_ClassDefaultObject))
    {
        // we only care if default objects have been changed eg. project settings objects like UGameMapSettings
        // add include/exclude filters here if required
        if (Object->IsA<UGameMapsSettings>() || Object->IsA<URenderStreamSettings>()) {
            DirtyAssetMetadata = true;
        }
    }
}

void FRenderStreamEditorModule::OnShutdownPostPackagesSaved()
{
    if (DirtyAssetMetadata)
    {
        // due to our metadata generation happening in OnBeginFrame we rely on the engine ticking in order detect that metadata should be generated
        // if however the metadata is dirty in this callback it means the editor is closing and won't tick again
        // therefore this is our last chance to generate metadata during this runtime, if we don't our metadata may be made stale
        GenerateAssetMetadata();
        DirtyAssetMetadata = false;
    }
}

void FRenderStreamEditorModule::RegisterSettings()
{
    if (ISettingsModule* SettingsModule = FModuleManager::GetModulePtr<ISettingsModule>("Settings"))
    {
        SettingsModule->RegisterSettings("Project", "Plugins", "DisguiseRenderStream",
            LOCTEXT("RuntimeSettingsName", "Disguise RenderStream"),
            LOCTEXT("RuntimeSettingsDescription", "Project settings for Disguise RenderStream plugin"),
            GetMutableDefault<URenderStreamSettings>()
        );
    }
}

void FRenderStreamEditorModule::UnregisterSettings()
{
    if (ISettingsModule* SettingsModule = FModuleManager::GetModulePtr<ISettingsModule>("Settings"))
    {
        SettingsModule->UnregisterSettings("Project", "Plugins", "DisguiseRenderStream");
    }
}

#undef LOCTEXT_NAMESPACE

IMPLEMENT_MODULE(FRenderStreamEditorModule, RenderStreamEditor);
