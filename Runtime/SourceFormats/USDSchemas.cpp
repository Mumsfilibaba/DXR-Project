#include "Core/Containers/Map.h"
#include "Core/Templates/CString.h"
#include "SourceFormats/USDSchemaTables.h"

static constexpr const CHAR_T* InstanceToken = TEXT("__INSTANCE_NAME__");

// The rows of SchemaProperties for each schema, built the first time a property is looked up
static const TMap<FString, TArray<int32>>& GetPropertiesBySchema()
{
    static const TMap<FString, TArray<int32>> PropertiesBySchema = []()
    {
        TMap<FString, TArray<int32>> Result;
        for (int32 Row = 0; Row < static_cast<int32>(sizeof(SchemaProperties) / sizeof(SchemaProperties[0])); ++Row)
        {
            const FString Schema = SchemaProperties[Row].Schema;
            if (TArray<int32>* Rows = Result.Find(Schema))
            {
                Rows->Add(Row);
            }
            else
            {
                Result.Add(Schema, TArray<int32>({ Row }));
            }
        }

        return Result;
    }();

    return PropertiesBySchema;
}

const FUSDTypedSchema* USDSchemas::FindTypedSchema(const FString& Name)
{
    for (const FUSDTypedSchema& Schema : TypedSchemas)
    {
        if (Name == Schema.Name)
        {
            return &Schema;
        }
    }

    return nullptr;
}

const FUSDAPISchema* USDSchemas::FindAPISchema(const FString& Name)
{
    for (const FUSDAPISchema& Schema : APISchemas)
    {
        if (Name == Schema.Name)
        {
            return &Schema;
        }
    }

    return nullptr;
}

void USDSchemas::GetAppliedSchemas(const FString& TypeName, const TArray<FString>& Authored, TArray<FString>& OutApplied)
{
    OutApplied.Clear();
    const FUSDTypedSchema* Type = FindTypedSchema(TypeName);
    if (Type && Type->bConcrete)
    {
        AppendWords(Type->BuiltinAPIs, OutApplied);
    }

    for (const FString& Name : Authored)
    {
        int32 Colon = -1;
        for (int32 Index = 0; Index < Name.Length() && Colon < 0; ++Index)
        {
            Colon = Name[Index] == ':' ? Index : -1;
        }

        const FUSDAPISchema* API = FindAPISchema(Colon >= 0 ? Name.SubString(0, Colon) : Name);
        if (!API || API->Kind == EUSDAPISchemaKind::NonApplied || (API->Kind == EUSDAPISchemaKind::MultipleApply) != (Colon > 0))
        {
            continue;
        }

        OutApplied.Add(Name);
        AppendWords(API->BuiltinAPIs, OutApplied);
    }
}

const FUSDSchemaProperty* USDSchemas::FindProperty(const FString& TypeName, const TArray<FString>& Applied, const FString& Name)
{
    const TMap<FString, TArray<int32>>& PropertiesBySchema = GetPropertiesBySchema();
    const FUSDTypedSchema* Type = FindTypedSchema(TypeName);
    if (Type && Type->bConcrete)
    {
        if (const TArray<int32>* Rows = PropertiesBySchema.Find(TypeName))
        {
            for (int32 Row : *Rows)
            {
                if (Name == SchemaProperties[Row].Name)
                {
                    return &SchemaProperties[Row];
                }
            }
        }
    }

    for (const FString& Schema : Applied)
    {
        int32 Colon = -1;
        for (int32 Index = 0; Index < Schema.Length() && Colon < 0; ++Index)
        {
            Colon = Schema[Index] == ':' ? Index : -1;
        }

        const FString  Base     = Colon >= 0 ? Schema.SubString(0, Colon) : Schema;
        const FString  Instance = Colon >= 0 ? Schema.SubString(Colon + 1, Schema.Length() - Colon - 1) : FString();
        const TArray<int32>* Rows = PropertiesBySchema.Find(Base);
        for (int32 Index = 0; Rows && Index < Rows->Size(); ++Index)
        {
            const FUSDSchemaProperty& Property = SchemaProperties[(*Rows)[Index]];
            FString Defined = Property.Name;
            const int32 Token = Defined.Find(InstanceToken);
            if (Token >= 0 && !Instance.IsEmpty())
            {
                Defined = Defined.SubString(0, Token) + Instance + Defined.SubString(Token + 17, Defined.Length() - Token - 17);
            }

            if (Name == Defined)
            {
                return &Property;
            }
        }
    }

    return nullptr;
}

void USDSchemas::AppendWords(const CHAR_T* List, TArray<FString>& OutWords)
{
    const int32 Length = static_cast<int32>(CString::Strlen(List));
    for (int32 Start = 0; Start < Length;)
    {
        int32 End = Start;
        while (End < Length && List[End] != ' ')
        {
            ++End;
        }

        if (End > Start)
        {
            OutWords.Add(FString(List + Start, End - Start));
        }

        Start = End + 1;
    }
}
