#include "DwabMediaSourceFactory.h"

#include "AssetTypeCategories.h"
#include "DwabMediaSource.h"

UDwabMediaSourceFactory::UDwabMediaSourceFactory(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	SupportedClass = UDwabMediaSource::StaticClass();
	bCreateNew = true;
	bEditAfterNew = true;
}

UObject* UDwabMediaSourceFactory::FactoryCreateNew(UClass* InClass, UObject* InParent, FName InName, EObjectFlags InFlags, UObject* InContext, FFeedbackContext* InWarn)
{
	return NewObject<UDwabMediaSource>(InParent, InClass, InName, InFlags);
}

uint32 UDwabMediaSourceFactory::GetMenuCategories() const
{
	return EAssetTypeCategories::Media;
}

bool UDwabMediaSourceFactory::ShouldShowInNewMenu() const
{
	return true;
}
