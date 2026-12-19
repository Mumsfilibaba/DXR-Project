#pragma once
#include "Core/Core.h"
#include "Core/Math/MathHash.h"
#include "Core/Math/Vector3.h"
#include "Core/Math/FormatStructs.h"
#include "Core/Templates/Utility/BitCast.h"

// A float's bits with -0 made +0: vertices weld on these, exactly, so that which vertices merge doesn't depend on a hash table's layout
FORCEINLINE uint32 GetWeldBits(float Value)
{
    const uint32 Bits = BitCast<uint32>(Value);
    return Bits == 0x80000000u ? 0u : Bits;
}

// +0 in place of -0, on the bits, since fast floating-point math drops an added zero
FORCEINLINE FVector3 FoldNegativeZero(const FVector3& Vector)
{
    return FVector3(BitCast<float>(GetWeldBits(Vector.X)), BitCast<float>(GetWeldBits(Vector.Y)), BitCast<float>(GetWeldBits(Vector.Z)));
}

struct FSourceVertex
{
    static constexpr int32 NumWeldWords = 12;

    FSourceVertex()
        : Position()
        , Normal()
        , Tangent()
        , TangentSign(1.0f)
        , TexCoord()
    {
    }

    FSourceVertex(const FVector3& InPosition, const FVector3& InNormal, const FVector3& InTangent, const FVector2& InTexCoord)
        : Position(InPosition)
        , Normal(InNormal)
        , Tangent(InTangent)
        , TangentSign(1.0f)
        , TexCoord(InTexCoord)
    {
    }

    FSourceVertex(const FVector3& InPosition, const FVector3& InNormal, const FVector3& InTangent, float InTangentSign, const FVector2& InTexCoord)
        : Position(InPosition)
        , Normal(InNormal)
        , Tangent(InTangent)
        , TangentSign(InTangentSign)
        , TexCoord(InTexCoord)
    {
    }

    // The floats as welding compares and hashes them
    void GetWeldWords(uint32 (&OutWords)[NumWeldWords]) const
    {
        const float Values[NumWeldWords] = { Position.X, Position.Y, Position.Z, Normal.X, Normal.Y, Normal.Z, Tangent.X, Tangent.Y, Tangent.Z, TangentSign, TexCoord.X, TexCoord.Y };
        for (int32 Index = 0; Index < NumWeldWords; ++Index)
        {
            OutWords[Index] = GetWeldBits(Values[Index]);
        }
    }

    // Exactly, with -0 and +0 alike, as the hash sees them: vectors' own == compares within a tolerance the hash can't
    bool operator==(const FSourceVertex& Other) const
    {
        uint32 Words[NumWeldWords];
        uint32 OtherWords[NumWeldWords];
        GetWeldWords(Words);
        Other.GetWeldWords(OtherWords);
        for (int32 Index = 0; Index < NumWeldWords; ++Index)
        {
            if (Words[Index] != OtherWords[Index])
            {
                return false;
            }
        }

        return true;
    }

    bool operator!=(const FSourceVertex& Other) const
    {
        return !(*this == Other);
    }

    FVector3 Position;
    FVector3 Normal;
    FVector3 Tangent;
    float    TangentSign;
    FVector2 TexCoord;
};

template<>
struct THash<FSourceVertex>
{
    static uint64 GetHash(const FSourceVertex& Vertex)
    {
        uint32 Words[FSourceVertex::NumWeldWords];
        Vertex.GetWeldWords(Words);
        uint64 Result = Words[0];
        for (int32 Index = 1; Index < FSourceVertex::NumWeldWords; ++Index)
        {
            HashCombine<uint32>(Result, Words[Index]);
        }

        return Result;
    }
};

struct FVertexAttributes
{
    FVertexAttributes()
        : Normal()
        , Tangent()
        , TexCoord()
    {
    }

    FVertexAttributes(const FVector3& InNormal, const FVector3& InTangent, float InTangentSign, const FVector2& InTexCoord)
        : Normal(InNormal)
        , Tangent(InTangent, InTangentSign)
        , TexCoord(InTexCoord)
    {
    }

    bool operator==(const FVertexAttributes& Other) const
    {
        return Normal == Other.Normal && Tangent == Other.Tangent && TexCoord == Other.TexCoord;
    }

    bool operator!=(const FVertexAttributes& Other) const
    {
        return !(*this == Other);
    }

    FRGBA16Snorm Normal;   // w unused
    FRGBA16Snorm Tangent;  // w = handedness sign
    FVector2     TexCoord;
};

static_assert(sizeof(FVertexAttributes) == 24, "FVertexAttributes must match the attribute stream stride");
static_assert(OFFSETOF(FVertexAttributes, Tangent) == 8, "The TANGENT input element expects Tangent at offset 8");
static_assert(OFFSETOF(FVertexAttributes, TexCoord) == 16, "The TEXCOORD input element expects TexCoord at offset 16");

template<>
struct THash<FVertexAttributes>
{
    static uint64 GetHash(const FVertexAttributes& Vertex)
    {
        uint64 Result = THash<FRGBA16Snorm>::GetHash(Vertex.Normal);
        HashCombine<FRGBA16Snorm>(Result, Vertex.Tangent);
        HashCombine<FVector2>(Result, Vertex.TexCoord);
        return Result;
    }
};
