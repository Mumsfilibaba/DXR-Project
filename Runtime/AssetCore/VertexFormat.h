#pragma once
#include "Core/Core.h"
#include "Core/Math/MathHash.h"
#include "Core/Math/Vector3.h"
#include "Core/Math/FormatStructs.h"
#include "Core/Math/Color.h"
#include "Core/Templates/Utility/BitCast.h"

#include <cmath>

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
    static constexpr int32 NumWeldFloats = 12;
    static constexpr int32 NumWeldWords  = NumWeldFloats + 1;

    // A vertex colour as the Color stream holds it, from linear values: red, green and blue sRGB-encoded so dark colours keep their steps in 8 bits,
    // alpha as it is
    static FColor MakeColor(float R, float G, float B, float A)
    {
        return MakeEncodedColor(EncodeSRGB(R), EncodeSRGB(G), EncodeSRGB(B), A);
    }

    // A vertex colour from values already sRGB-encoded, as FBX's colour layers hold them
    static FColor MakeEncodedColor(float R, float G, float B, float A)
    {
        return FFloatColor(R, G, B, A).ToColor();
    }

    static float EncodeSRGB(float Value)
    {
        const float Clamped = Math::Clamp(Value, 0.0f, 1.0f);
        return Clamped <= 0.0031308f ? Clamped * 12.92f : 1.055f * std::pow(Clamped, 1.0f / 2.4f) - 0.055f;
    }

    static float DecodeSRGB(float Value)
    {
        const float Clamped = Math::Clamp(Value, 0.0f, 1.0f);
        return Clamped <= 0.04045f ? Clamped / 12.92f : std::pow((Clamped + 0.055f) / 1.055f, 2.4f);
    }

    FSourceVertex()
        : Position()
        , Normal()
        , Tangent()
        , TangentSign(1.0f)
        , TexCoord()
        , Color(255, 255, 255, 255)
    {
    }

    FSourceVertex(const FVector3& InPosition, const FVector3& InNormal, const FVector3& InTangent, const FVector2& InTexCoord)
        : Position(InPosition)
        , Normal(InNormal)
        , Tangent(InTangent)
        , TangentSign(1.0f)
        , TexCoord(InTexCoord)
        , Color(255, 255, 255, 255)
    {
    }

    FSourceVertex(const FVector3& InPosition, const FVector3& InNormal, const FVector3& InTangent, float InTangentSign, const FVector2& InTexCoord)
        : Position(InPosition)
        , Normal(InNormal)
        , Tangent(InTangent)
        , TangentSign(InTangentSign)
        , TexCoord(InTexCoord)
        , Color(255, 255, 255, 255)
    {
    }

    // The floats' bits and the colour as welding compares and hashes them
    void GetWeldWords(uint32 (&OutWords)[NumWeldWords]) const
    {
        const float Values[NumWeldFloats] = { Position.X, Position.Y, Position.Z, Normal.X, Normal.Y, Normal.Z, Tangent.X, Tangent.Y, Tangent.Z, TangentSign, TexCoord.X, TexCoord.Y };
        for (int32 Index = 0; Index < NumWeldFloats; ++Index)
        {
            OutWords[Index] = GetWeldBits(Values[Index]);
        }

        OutWords[NumWeldFloats] = Color.ToPackedRGBA();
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

    // White where the source has no colours
    FColor   Color;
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
