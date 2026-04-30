#pragma once

#include "Factories/Factory.h"
#include "DwabMediaSourceFactory.generated.h"

UCLASS(hidecategories=Object)
class UDwabMediaSourceFactory : public UFactory
{
	GENERATED_BODY()

public:
	explicit UDwabMediaSourceFactory(const FObjectInitializer& ObjectInitializer);

	virtual UObject* FactoryCreateNew(UClass* InClass, UObject* InParent, FName InName, EObjectFlags InFlags, UObject* InContext, FFeedbackContext* InWarn) override;
	virtual uint32 GetMenuCategories() const override;
	virtual bool ShouldShowInNewMenu() const override;
};
