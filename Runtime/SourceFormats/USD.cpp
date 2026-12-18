#include "Core/Math/Float.h"
#include "Core/Memory/Memory.h"
#include "SourceFormats/USD.h"

#include <cmath>

bool USD::IsUSDA(const uint8* Data, uint64 Size)
{
    return Size >= 5 && Memory::Memcmp(Data, "#usda", 5) == 0;
}

bool USD::IsUSDC(const uint8* Data, uint64 Size)
{
    return Size >= 8 && Memory::Memcmp(Data, "PXR-USDC", 8) == 0;
}

bool USD::Read(const uint8* Data, uint64 Size, FUSDLayer& OutLayer, FString& OutError)
{
    if (IsUSDC(Data, Size))
    {
        return ReadUSDC(Data, Size, OutLayer, OutError);
    }

    if (IsUSDA(Data, Size))
    {
        return ReadUSDA(Data, Size, OutLayer, OutError);
    }

    OutError = FString(TEXT("it's neither a USDA text layer nor a USDC crate file"));
    return false;
}

const FUSDSpec* USD::FindSpec(const FUSDLayer& Layer, const FString& Path)
{
    const int32* Index = Layer.SpecIndices.Find(Path);
    return Index ? &Layer.Specs[*Index] : nullptr;
}

const FUSDValue* USD::FindField(const FUSDSpec& Spec, const CHAR_T* Name)
{
    for (const FUSDField& Field : Spec.Fields)
    {
        if (Field.Name == Name)
        {
            return &Field.Value;
        }
    }

    return nullptr;
}

int32 USD::GetComponentSize(EUSDValueType Type)
{
    switch (Type)
    {
        case EUSDValueType::Bool:
        case EUSDValueType::UChar:
        case EUSDValueType::Specifier:
        case EUSDValueType::Permission:
        case EUSDValueType::Variability:
            return 1;

        case EUSDValueType::Half: case EUSDValueType::Vec2h: case EUSDValueType::Vec3h: case EUSDValueType::Vec4h: case EUSDValueType::Quath:
            return 2;

        case EUSDValueType::Int: case EUSDValueType::UInt: case EUSDValueType::Float: case EUSDValueType::Vec2f: case EUSDValueType::Vec3f:
        case EUSDValueType::Vec4f: case EUSDValueType::Quatf: case EUSDValueType::Vec2i: case EUSDValueType::Vec3i: case EUSDValueType::Vec4i:
            return 4;

        case EUSDValueType::Int64: case EUSDValueType::UInt64: case EUSDValueType::Double: case EUSDValueType::TimeCode: case EUSDValueType::Vec2d:
        case EUSDValueType::Vec3d: case EUSDValueType::Vec4d: case EUSDValueType::Quatd: case EUSDValueType::Matrix2d: case EUSDValueType::Matrix3d:
        case EUSDValueType::Matrix4d: case EUSDValueType::DoubleVector: case EUSDValueType::LayerOffsetVector: case EUSDValueType::Spline:
            return 8;

        default:
            return 0;
    }
}

int32 USD::GetNumComponents(EUSDValueType Type)
{
    switch (Type)
    {
        case EUSDValueType::Vec2d: case EUSDValueType::Vec2f: case EUSDValueType::Vec2h: case EUSDValueType::Vec2i: return 2;
        case EUSDValueType::Vec3d: case EUSDValueType::Vec3f: case EUSDValueType::Vec3h: case EUSDValueType::Vec3i: return 3;
        case EUSDValueType::Vec4d: case EUSDValueType::Vec4f: case EUSDValueType::Vec4h: case EUSDValueType::Vec4i:
        case EUSDValueType::Quatd: case EUSDValueType::Quatf: case EUSDValueType::Quath: case EUSDValueType::Matrix2d: return 4;
        case EUSDValueType::Matrix3d:                                                                                  return 9;
        case EUSDValueType::Matrix4d:                                                                                  return 16;
        default:                                                                                                       return 1;
    }
}

int32 USD::GetNumElements(const FUSDValue& Value)
{
    const int32 Size = GetComponentSize(Value.Type) * GetNumComponents(Value.Type);
    return Size > 0 ? Value.Data.Size() / Size : 0;
}

double USD::GetComponent(const FUSDValue& Value, int32 Index)
{
    const int32 Size = GetComponentSize(Value.Type);
    if (Size == 0 || (Index + 1) * Size > Value.Data.Size())
    {
        return 0.0;
    }

    const uint8* At = Value.Data.Data() + int64(Index) * Size;
    switch (Value.Type)
    {
        case EUSDValueType::Bool:
        case EUSDValueType::UChar:
        case EUSDValueType::Specifier:
        case EUSDValueType::Permission:
        case EUSDValueType::Variability:
            return double(*At);

        case EUSDValueType::Int: case EUSDValueType::Vec2i: case EUSDValueType::Vec3i: case EUSDValueType::Vec4i:
        {
            int32 Number = 0;
            Memory::Memcpy(&Number, At, sizeof(Number));
            return double(Number);
        }

        case EUSDValueType::UInt:
        {
            uint32 Number = 0;
            Memory::Memcpy(&Number, At, sizeof(Number));
            return double(Number);
        }

        case EUSDValueType::Int64:
        {
            int64 Number = 0;
            Memory::Memcpy(&Number, At, sizeof(Number));
            return double(Number);
        }

        case EUSDValueType::UInt64:
        {
            uint64 Number = 0;
            Memory::Memcpy(&Number, At, sizeof(Number));
            return double(Number);
        }

        case EUSDValueType::Half: case EUSDValueType::Vec2h: case EUSDValueType::Vec3h: case EUSDValueType::Vec4h: case EUSDValueType::Quath:
        {
            FFloat16 Half;
            Memory::Memcpy(&Half.Encoded, At, sizeof(uint16));
            return double(Half.GetFloat());
        }

        case EUSDValueType::Float: case EUSDValueType::Vec2f: case EUSDValueType::Vec3f: case EUSDValueType::Vec4f: case EUSDValueType::Quatf:
        {
            float Number = 0.0f;
            Memory::Memcpy(&Number, At, sizeof(Number));
            return double(Number);
        }

        default:
        {
            double Number = 0.0;
            Memory::Memcpy(&Number, At, sizeof(Number));
            return Number;
        }
    }
}

FUSDMatrix USD::MakeIdentity()
{
    FUSDMatrix Result = {};
    for (int32 Index = 0; Index < 4; ++Index)
    {
        Result.M[Index][Index] = 1.0;
    }

    return Result;
}

FUSDMatrix USD::Multiply(const FUSDMatrix& Left, const FUSDMatrix& Right)
{
    FUSDMatrix Result = {};
    for (int32 Row = 0; Row < 4; ++Row)
    {
        for (int32 Column = 0; Column < 4; ++Column)
        {
            for (int32 Index = 0; Index < 4; ++Index)
            {
                Result.M[Row][Column] += Left.M[Row][Index] * Right.M[Index][Column];
            }
        }
    }

    return Result;
}

FUSDMatrix USD::Invert(const FUSDMatrix& Matrix)
{
    double Work[4][8];
    for (int32 Row = 0; Row < 4; ++Row)
    {
        for (int32 Column = 0; Column < 4; ++Column)
        {
            Work[Row][Column]     = Matrix.M[Row][Column];
            Work[Row][Column + 4] = Row == Column ? 1.0 : 0.0;
        }
    }

    for (int32 Column = 0; Column < 4; ++Column)
    {
        int32 Pivot = Column;
        for (int32 Row = Column + 1; Row < 4; ++Row)
        {
            Pivot = std::fabs(Work[Row][Column]) > std::fabs(Work[Pivot][Column]) ? Row : Pivot;
        }

        if (std::fabs(Work[Pivot][Column]) < 1.0e-300)
        {
            return Matrix;
        }

        for (int32 Index = 0; Index < 8; ++Index)
        {
            const double Swap = Work[Column][Index];
            Work[Column][Index] = Work[Pivot][Index];
            Work[Pivot][Index]  = Swap;
        }

        const double Scale = 1.0 / Work[Column][Column];
        for (int32 Index = 0; Index < 8; ++Index)
        {
            Work[Column][Index] *= Scale;
        }

        for (int32 Row = 0; Row < 4; ++Row)
        {
            if (Row != Column && Work[Row][Column] != 0.0)
            {
                const double Factor = Work[Row][Column];
                for (int32 Index = 0; Index < 8; ++Index)
                {
                    Work[Row][Index] -= Factor * Work[Column][Index];
                }
            }
        }
    }

    FUSDMatrix Result;
    for (int32 Row = 0; Row < 4; ++Row)
    {
        for (int32 Column = 0; Column < 4; ++Column)
        {
            Result.M[Row][Column] = Work[Row][Column + 4];
        }
    }

    return Result;
}
