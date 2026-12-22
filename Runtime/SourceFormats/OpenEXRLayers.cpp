#include "Core/Math/Float.h"
#include "Core/Math/Math.h"
#include "Core/Tasks/ParallelFor.h"
#include "SourceFormats/OpenEXR.h"

// Layers, views and colour, after OpenEXR's ImfMultiView, ImfRgbaFile, ImfRgbaYca, ImfChromaticities and ImfAcesFile (BSD-3-Clause, Copyright
// Contributors to the OpenEXR Project, see LICENSE-OpenEXR.md): which channels make up a picture in the default view, how luminance and
// chroma become RGB, and how one set of primaries converts to another

// OpenEXR's chroma filter: the weights of the samples at odd distances from the one rebuilt, from 13 before it to 13 after, in the order
// its sums take them
static constexpr int32 ChromaTaps                = 14;
static constexpr float ChromaFilter[ChromaTaps] = { 0.002128f, -0.007540f, 0.019597f, -0.043159f, 0.087929f, -0.186077f, 0.627123f,
    0.627123f, -0.186077f, 0.087929f, -0.043159f, 0.019597f, -0.007540f, 0.002128f };

// The fewest pixels worth a task of their own
static constexpr int32 PixelsPerJob = 65536;

// Each step rounds as OpenEXR's do, so the order of its float operations is kept
DISABLE_FAST_FLOAT_MATH

// Luminance and chroma, one value each per pixel of a line, as OpenEXR's RGBA reader keeps them
struct FYcaLine
{
    TArray<float> Luminance;
    TArray<float> RedChroma;
    TArray<float> BlueChroma;
    TArray<float> Alpha;
};

static float ToHalf(float Value)
{
    return FFloat16(Value).GetFloat();
}

// Which of a layer's channels a channel name's last part names, by letter or word in either case
static int32* FindLayerSlot(FEXRLayer& Layer, const FString& Base)
{
    const auto Is = [&Base](const CHAR_T* Letter, const CHAR_T* Word)
    {
        return Base.Equals(Letter, EStringCaseType::NoCase) || (Word && Base.Equals(Word, EStringCaseType::NoCase));
    };

    if (Is(TEXT("R"), TEXT("red")))
    {
        return &Layer.Red;
    }
    else if (Is(TEXT("G"), TEXT("green")))
    {
        return &Layer.Green;
    }
    else if (Is(TEXT("B"), TEXT("blue")))
    {
        return &Layer.Blue;
    }
    else if (Is(TEXT("A"), TEXT("alpha")))
    {
        return &Layer.Alpha;
    }
    else if (Is(TEXT("Y"), nullptr))
    {
        return &Layer.Luminance;
    }
    else if (Is(TEXT("RY"), nullptr))
    {
        return &Layer.RedChroma;
    }
    else if (Is(TEXT("BY"), nullptr))
    {
        return &Layer.BlueChroma;
    }

    return nullptr;
}

// RGB to XYZ for row vectors, as ImfChromaticities' RGBtoXYZ works it out with Y 1 for white
FMatrix3 OpenEXR::GetRGBToXYZ(const FEXRChromaticities& Chromaticities)
{
    const FEXRChromaticity& Red   = Chromaticities.Red;
    const FEXRChromaticity& Green = Chromaticities.Green;
    const FEXRChromaticity& Blue  = Chromaticities.Blue;
    const FEXRChromaticity& White = Chromaticities.White;

    const float X = White.X / White.Y;
    const float Y = 1.0f;
    const float Z = (1.0f - White.X - White.Y) / White.Y;

    const float Denominator = Red.X * (Blue.Y - Green.Y) + Blue.X * (Green.Y - Red.Y) + Green.X * (Red.Y - Blue.Y);
    const float RedScale    = (X * (Blue.Y - Green.Y) - Green.X * (Y * (Blue.Y - 1.0f) + Blue.Y * (X + Z)) + Blue.X * (Y * (Green.Y - 1.0f) + Green.Y * (X + Z))) / Denominator;
    const float GreenScale  = (X * (Red.Y - Blue.Y) + Red.X * (Y * (Blue.Y - 1.0f) + Blue.Y * (X + Z)) - Blue.X * (Y * (Red.Y - 1.0f) + Red.Y * (X + Z))) / Denominator;
    const float BlueScale   = (X * (Green.Y - Red.Y) - Red.X * (Y * (Green.Y - 1.0f) + Green.Y * (X + Z)) + Green.X * (Y * (Red.Y - 1.0f) + Red.Y * (X + Z))) / Denominator;

    return FMatrix3(
        RedScale * Red.X, RedScale * Red.Y, RedScale * (1.0f - Red.X - Red.Y),
        GreenScale * Green.X, GreenScale * Green.Y, GreenScale * (1.0f - Green.X - Green.Y),
        BlueScale * Blue.X, BlueScale * Blue.Y, BlueScale * (1.0f - Blue.X - Blue.Y));
}

// Spreads a channel's samples in one level over every pixel they cover, Stride floats apart in Output
static void SpreadChannel(const FEXRImage& Image, int32 LevelIndex, int32 ChannelIndex, float* Output, int32 Stride)
{
    const FEXRLevel&   Level   = Image.Levels[LevelIndex];
    const FEXRChannel& Channel = Image.Header.Channels[ChannelIndex];
    const int32        Samples = Level.Width / Channel.XSampling;
    const uint8*       Data    = Level.ChannelData[ChannelIndex].Data();
    Tasks::ParallelForRange(Level.Height, [&](int32 Begin, int32 End)
    {
        TArray<float> Line;
        Line.Resize(Samples);
        for (int32 Y = Begin; Y < End; ++Y)
        {
            OpenEXR::ConvertSamples(Channel.Type, Data, int64(Y / Channel.YSampling) * Samples, Samples, Line.Data());
            float* Out = Output + int64(Y) * Level.Width * Stride;
            for (int32 X = 0; X < Level.Width; ++X, Out += Stride)
            {
                *Out = Line[X / Channel.XSampling];
            }
        }
    }, PixelsPerJob / Math::Max(Level.Width, 1));
}

// A line's luminance, alpha and chroma: the chroma, sampled at every other pixel of every other line, rebuilt between its samples on the
// lines that have it with the edge samples repeated beyond them (ImfRgbaYca's reconstructChromaHoriz)
static void ReadYcaLine(const TArray64<float> (&Planes)[4], int32 Width, int32 Line, bool bChromaLine, FYcaLine& OutLine)
{
    OutLine.Luminance.Resize(Width);
    OutLine.Alpha.Resize(Width);
    OutLine.RedChroma.Reset(Width, 0.0f);
    OutLine.BlueChroma.Reset(Width, 0.0f);

    // OpenEXR's RGBA reader holds every value as a half
    for (int32 X = 0; X < Width; ++X)
    {
        OutLine.Luminance[X] = ToHalf(Planes[0][Line * Width + X]);
        OutLine.Alpha[X]     = Planes[3].IsEmpty() ? 1.0f : ToHalf(Planes[3][Line * Width + X]);
    }

    if (!bChromaLine)
    {
        return;
    }

    const int32 ChromaWidth = Width / 2;
    const auto  Sample = [&](const TArray64<float>& Chroma, int32 X)
    {
        // The samples stand at even pixels; past either edge the first or the last stands in
        const int32 Clamped = X < 0 ? 0 : (X > Width - 2 ? Width - 2 : X);
        return Chroma[(Line / 2) * ChromaWidth + Clamped / 2];
    };

    for (int32 X = 0; X < Width; ++X)
    {
        for (int32 Plane = 1; Plane <= 2; ++Plane)
        {
            TArray<float>& Chroma = Plane == 1 ? OutLine.RedChroma : OutLine.BlueChroma;

            float Value = Sample(Planes[Plane], X);
            if (X & 1)
            {
                Value = 0.0f;
                for (int32 Tap = 0; Tap < ChromaTaps; ++Tap)
                {
                    Value += Sample(Planes[Plane], X - 13 + Tap * 2) * ChromaFilter[Tap];
                }
            }

            Chroma[X] = ToHalf(Value);
        }
    }
}

// YCAtoRGBA: both chroma 0 is grey exactly, otherwise R and B from their chroma and G from what of the luminance they leave
static void ToRGBA(const FVector3& Weights, float Luminance, float RedChroma, float BlueChroma, float Alpha, float* OutColor)
{
    if (RedChroma == 0.0f && BlueChroma == 0.0f)
    {
        OutColor[0] = OutColor[1] = OutColor[2] = Luminance;
    }
    else
    {
        const float Red  = (RedChroma + 1.0f) * Luminance;
        const float Blue = (BlueChroma + 1.0f) * Luminance;
        OutColor[0] = ToHalf(Red);
        OutColor[1] = ToHalf((Luminance - Red * Weights.X - Blue * Weights.Z) / Weights.Y);
        OutColor[2] = ToHalf(Blue);
    }

    OutColor[3] = Alpha;
}

static float GetSaturation(const float* Color)
{
    const float Max = Math::Max(Color[0], Math::Max(Color[1], Color[2]));
    const float Min = Math::Min(Color[0], Math::Min(Color[1], Color[2]));
    return Max > 0.0f ? 1.0f - Min / Max : 0.0f;
}

// ImfRgbaYca's fixSaturation: a pixel more saturated than a quarter of the way from its diagonal neighbours' mean to full is desaturated to
// that, keeping its luminance, since rebuilt chroma can overshoot at sharp edges
static void FixSaturation(const FVector3& Weights, const float* Above, const float* Line, const float* Below, int32 Width, float* OutLine)
{
    for (int32 X = 0; X < Width; ++X)
    {
        const int32 Left  = Math::Max(X - 1, 0) * 4;
        const int32 Right = Math::Min(X + 1, Width - 1) * 4;
        const float Mean  = Math::Min(1.0f, 0.25f * (GetSaturation(Above + Left) + GetSaturation(Above + Right) + GetSaturation(Below + Left) + GetSaturation(Below + Right)));

        const float* In         = Line + X * 4;
        float*       Out        = OutLine + X * 4;
        const float  Saturation = GetSaturation(In);
        const float  Limit      = Math::Min(1.0f, 1.0f - (1.0f - Mean) * 0.25f);
        Out[3] = In[3];

        if (Saturation <= Mean || Saturation <= Limit)
        {
            Out[0] = In[0];
            Out[1] = In[1];
            Out[2] = In[2];
            continue;
        }

        const float Factor = Limit / Saturation;
        const float Max    = Math::Max(In[0], Math::Max(In[1], In[2]));
        for (int32 Component = 0; Component < 3; ++Component)
        {
            Out[Component] = ToHalf(Math::Max(Max - (Max - In[Component]) * Factor, 0.0f));
        }

        const float InLuminance  = In[0] * Weights.X + In[1] * Weights.Y + In[2] * Weights.Z;
        const float OutLuminance = Out[0] * Weights.X + Out[1] * Weights.Y + Out[2] * Weights.Z;
        for (int32 Component = 0; OutLuminance > 0.0f && Component < 3; ++Component)
        {
            Out[Component] = ToHalf(Out[Component] * (InLuminance / OutLuminance));
        }
    }
}

// Y with RY and BY sampled every other pixel and line, as OpenEXR's RgbaInputFile::FromYca turns them into RGB: lines with chroma convert as
// they are, the others rebuild theirs from the lines around with the same filter down, lines past the edges read as the nearest it allows,
// and pixels are then checked for saturation against the lines either side
static void ConvertSubsampledChroma(const FEXRImage& Image, const FEXRLayer& Layer, const FVector3& Weights, TArray64<float>& OutColors)
{
    const FEXRLevel& Level  = Image.Levels[0];
    const int32      Width  = Level.Width;
    const int32      Height = Level.Height;

    TArray64<float> Planes[4];
    OpenEXR::GetChannelFloats(Image, Layer.Luminance, Planes[0]);
    OpenEXR::GetChannelFloats(Image, Layer.RedChroma, Planes[1]);
    OpenEXR::GetChannelFloats(Image, Layer.BlueChroma, Planes[2]);
    if (Layer.Alpha >= 0)
    {
        Planes[3].Resize(int64(Width) * Height);
        SpreadChannel(Image, 0, Layer.Alpha, Planes[3].Data(), 1);
    }

    // The data window starts on a line with chroma, as its sampling requires
    TArray<FYcaLine> Lines;
    Lines.Resize(Height);
    for (int32 Line = 0; Line < Height; ++Line)
    {
        ReadYcaLine(Planes, Width, Line, (Line & 1) == 0, Lines[Line]);
    }

    // OpenEXR reads a line above the window as the first and one below it as the last but one
    const auto GetLine = [&](int32 Line) -> const FYcaLine&
    {
        return Lines[Line < 0 ? 0 : (Line >= Height ? Height - 2 : Line)];
    };

    // RGB for the lines from one above the window to one below it, the extra ones only for the saturation check
    TArray64<float> Rgb;
    Rgb.Resize((int64(Height) + 2) * Width * 4);
    for (int32 Line = -1; Line <= Height; ++Line)
    {
        float* Out = Rgb.Data() + (int64(Line) + 1) * Width * 4;
        for (int32 X = 0; X < Width; ++X)
        {
            const FYcaLine& Center     = GetLine(Line);
            float           RedChroma  = Center.RedChroma[X];
            float           BlueChroma = Center.BlueChroma[X];
            if (Line & 1)
            {
                RedChroma  = 0.0f;
                BlueChroma = 0.0f;
                for (int32 Tap = 0; Tap < ChromaTaps; ++Tap)
                {
                    const FYcaLine& Source = GetLine(Line - 13 + Tap * 2);
                    RedChroma  += Source.RedChroma[X] * ChromaFilter[Tap];
                    BlueChroma += Source.BlueChroma[X] * ChromaFilter[Tap];
                }

                RedChroma  = ToHalf(RedChroma);
                BlueChroma = ToHalf(BlueChroma);
            }

            ToRGBA(Weights, Center.Luminance[X], RedChroma, BlueChroma, Center.Alpha[X], Out + X * 4);
        }
    }

    OutColors.Resize(int64(Width) * Height * 4);
    for (int32 Line = 0; Line < Height; ++Line)
    {
        const float* Above = Rgb.Data() + int64(Line) * Width * 4;
        FixSaturation(Weights, Above, Above + Width * 4, Above + Width * 8, Width, OutColors.Data() + int64(Line) * Width * 4);
    }
}

ENABLE_FAST_FLOAT_MATH

TArray<FString> OpenEXR::GetViews(const FEXRFile& File)
{
    TArray<FString> Views;
    for (const FEXRImage& Part : File.Parts)
    {
        for (const FString& View : Part.Header.Views)
        {
            Views.AddUnique(View);
        }
    }

    for (const FEXRImage& Part : File.Parts)
    {
        if (!Part.Header.View.IsEmpty())
        {
            Views.AddUnique(Part.Header.View);
        }
    }

    return Views;
}

TArray<FEXRLayer> OpenEXR::FindLayers(const FEXRFile& File, const FString& View)
{
    // The default view is the first a part lists, or else the first part's own; the view asked for is it unless another is named
    const TArray<FString> Views       = GetViews(File);
    const FString         DefaultView = Views.IsEmpty() ? FString() : Views[0];
    const FString         Chosen      = View.IsEmpty() ? DefaultView : View;
    const bool            bDefault    = Chosen.Equals(DefaultView);

    TArray<FEXRLayer> Found;
    for (int32 PartIndex = 0; PartIndex < File.Parts.Size(); ++PartIndex)
    {
        const FEXRHeader& Header = File.Parts[PartIndex].Header;
        if (!Header.View.IsEmpty() && !Header.View.Equals(Chosen))
        {
            continue;
        }

        const int32 FirstLayer = Found.Size();
        for (int32 ChannelIndex = 0; ChannelIndex < Header.Channels.Size(); ++ChannelIndex)
        {
            const FString& Name    = Header.Channels[ChannelIndex].Name;
            const int32    LastDot = Name.FindLast(TEXT("."));
            FString        Prefix  = LastDot == FString::InvalidIndex ? FString() : Name.SubString(0, LastDot);
            const FString  Base    = LastDot == FString::InvalidIndex ? Name : Name.SubString(LastDot + 1, Name.Length() - LastDot - 1);

            // In a multi-view part, a view's name second to last puts the channel in that view, and a channel without one is the default view's
            const int32   ViewDot     = Prefix.FindLast(TEXT("."));
            const FString ChannelView = LastDot == FString::InvalidIndex ? FString() : ViewDot == FString::InvalidIndex ? Prefix : Prefix.SubString(ViewDot + 1, Prefix.Length() - ViewDot - 1);
            if (!Header.Views.IsEmpty() && Header.Views.Contains(ChannelView))
            {
                if (!ChannelView.Equals(Chosen))
                {
                    continue;
                }

                Prefix = ViewDot == FString::InvalidIndex ? FString() : Prefix.SubString(0, ViewDot);
            }
            else if (!Header.Views.IsEmpty() && !bDefault)
            {
                continue;
            }

            FEXRLayer* Layer = nullptr;
            for (int32 Index = FirstLayer; Index < Found.Size() && !Layer; ++Index)
            {
                Layer = Found[Index].Name.Equals(Prefix) ? &Found[Index] : nullptr;
            }

            if (!Layer)
            {
                Layer            = &Found.Emplace();
                Layer->PartIndex = PartIndex;
                Layer->Name      = Prefix;
            }

            if (int32* Slot = FindLayerSlot(*Layer, Base))
            {
                *Slot = ChannelIndex;
            }
        }
    }

    TArray<FEXRLayer> Layers;
    for (const FEXRLayer& Layer : Found)
    {
        if (Layer.Red >= 0 || Layer.Green >= 0 || Layer.Blue >= 0 || Layer.Luminance >= 0)
        {
            Layers.Add(Layer);
        }
    }

    return Layers;
}

void OpenEXR::GetLayerColors(const FEXRFile& File, const FEXRLayer& Layer, int32 LevelIndex, TArray64<float>& OutColors)
{
    const FEXRImage& Image = File.Parts[Layer.PartIndex];
    const FEXRLevel& Level = Image.Levels[LevelIndex];

    // The luminance weights follow the part's primaries
    const FMatrix3 RGBToXYZ = OpenEXR::GetRGBToXYZ(Image.Header.Chromaticities.HasValue() ? Image.Header.Chromaticities.GetValue() : FEXRChromaticities());
    const FVector3 Weights  = FVector3(RGBToXYZ.M[0][1], RGBToXYZ.M[1][1], RGBToXYZ.M[2][1]) / (RGBToXYZ.M[0][1] + RGBToXYZ.M[1][1] + RGBToXYZ.M[2][1]);

    const bool bLuminance = Layer.Red < 0 && Layer.Green < 0 && Layer.Blue < 0 && Layer.Luminance >= 0;
    const bool bChroma    = bLuminance && Layer.RedChroma >= 0 && Layer.BlueChroma >= 0;
    if (bChroma)
    {
        const FEXRChannel& RedChroma  = Image.Header.Channels[Layer.RedChroma];
        const FEXRChannel& BlueChroma = Image.Header.Channels[Layer.BlueChroma];
        const bool         bHalved    = RedChroma.XSampling == 2 && RedChroma.YSampling == 2 && BlueChroma.XSampling == 2 && BlueChroma.YSampling == 2;
        if (bHalved && Image.Header.Channels[Layer.Luminance].XSampling == 1 && Image.Header.Channels[Layer.Luminance].YSampling == 1)
        {
            ConvertSubsampledChroma(Image, Layer, Weights, OutColors);
            return;
        }
    }

    // Grey from Y alone, and chroma sampled some other way than OpenEXR writes it, each sample spread over the pixels it covers and
    // converted as it stands
    int32 Sources[4] = { Layer.Red, Layer.Green, Layer.Blue, Layer.Alpha };
    if (bLuminance)
    {
        Sources[0] = Layer.Luminance;
        Sources[1] = bChroma ? Layer.RedChroma : Layer.Luminance;
        Sources[2] = bChroma ? Layer.BlueChroma : Layer.Luminance;
    }

    const int64 NumPixels = int64(Level.Width) * Level.Height;
    OutColors.Resize(NumPixels * 4);
    for (int32 Component = 0; Component < 4; ++Component)
    {
        if (Sources[Component] >= 0)
        {
            SpreadChannel(Image, LevelIndex, Sources[Component], OutColors.Data() + Component, 4);
            continue;
        }

        for (int64 Pixel = 0; Pixel < NumPixels; ++Pixel)
        {
            OutColors[Pixel * 4 + Component] = Component == 3 ? 1.0f : 0.0f;
        }
    }

    for (int64 Pixel = 0; bChroma && Pixel < NumPixels; ++Pixel)
    {
        float* Color = OutColors.Data() + Pixel * 4;
        ToRGBA(Weights, Color[0], Color[1], Color[2], Color[3], Color);
    }
}

FMatrix3 OpenEXR::GetRec709Matrix(const FEXRHeader& Header)
{
    // The Bradford cone response matrix and its inverse, for row vectors, as ImfAcesFile has them
    const FMatrix3 BradfordCone(0.895100f, -0.750200f, 0.038900f, 0.266400f, 1.713500f, -0.068500f, -0.161400f, 0.036700f, 1.029600f);
    const FMatrix3 BradfordConeInverse(0.986993f, 0.432305f, -0.008529f, -0.147054f, 0.518360f, 0.040043f, 0.159963f, 0.049291f, 0.968487f);

    const FEXRChromaticities Rec709;
    FEXRChromaticities       Source = Header.Chromaticities.HasValue() ? Header.Chromaticities.GetValue() : Rec709;

    const auto IsSame = [](const FEXRChromaticity& First, const FEXRChromaticity& Second)
    {
        return First.X == Second.X && First.Y == Second.Y;
    };

    if (!Header.AdoptedNeutral.HasValue() && IsSame(Source.Red, Rec709.Red) && IsSame(Source.Green, Rec709.Green) && IsSame(Source.Blue, Rec709.Blue) &&
        IsSame(Source.White, Rec709.White))
    {
        return FMatrix3::Identity();
    }

    // An adopted neutral stands for the white, as ImfAcesFile takes it, and is adapted to D65; without one the conversion is colorimetric,
    // which is how OpenEXR's XYZ sample image matches its Rec. 709 one
    const bool bAdapt = Header.AdoptedNeutral.HasValue();
    if (bAdapt)
    {
        Source.White = Header.AdoptedNeutral.GetValue();
    }

    const auto ToXYZ = [](const FEXRChromaticity& White)
    {
        return FVector3(White.X / White.Y, 1.0f, (1.0f - White.X - White.Y) / White.Y);
    };

    FMatrix3 Matrix = GetRGBToXYZ(Source);
    if (bAdapt)
    {
        const FVector3 Ratio = (BradfordCone * ToXYZ(Rec709.White)) / (BradfordCone * ToXYZ(Source.White));
        Matrix = Matrix * BradfordCone * FMatrix3::Scale(Ratio) * BradfordConeInverse;
    }

    return Matrix * GetRGBToXYZ(Rec709).GetInverse();
}
