#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/Map.h"
#include "Core/Containers/SharedPtr.h"
#include "Core/Containers/String.h"

enum class EUSDValueType : uint8
{
    /** @brief Invalid to AnimationBlock are numbered as crate files number them */
    Invalid             = 0,
    Bool                = 1,
    UChar               = 2,
    Int                 = 3,
    UInt                = 4,
    Int64               = 5,
    UInt64              = 6,
    Half                = 7,
    Float               = 8,
    Double              = 9,
    String              = 10,
    Token               = 11,
    AssetPath           = 12,
    Matrix2d            = 13,
    Matrix3d            = 14,
    Matrix4d            = 15,
    Quatd               = 16,
    Quatf               = 17,
    Quath               = 18,
    Vec2d               = 19,
    Vec2f               = 20,
    Vec2h               = 21,
    Vec2i               = 22,
    Vec3d               = 23,
    Vec3f               = 24,
    Vec3h               = 25,
    Vec3i               = 26,
    Vec4d               = 27,
    Vec4f               = 28,
    Vec4h               = 29,
    Vec4i               = 30,
    Dictionary          = 31,
    TokenListOp         = 32,
    StringListOp        = 33,
    PathListOp          = 34,
    ReferenceListOp     = 35,
    IntListOp           = 36,
    Int64ListOp         = 37,
    UIntListOp          = 38,
    UInt64ListOp        = 39,
    PathVector          = 40,
    TokenVector         = 41,
    Specifier           = 42,
    Permission          = 43,
    Variability         = 44,
    VariantSelectionMap = 45,
    TimeSamples         = 46,
    Payload             = 47,
    DoubleVector        = 48,
    LayerOffsetVector   = 49,
    StringVector        = 50,
    ValueBlock          = 51,
    Value               = 52,
    UnregisteredValue   = 53,
    UnregisteredListOp  = 54,
    PayloadListOp       = 55,
    TimeCode            = 56,
    PathExpression      = 57,
    Relocates           = 58,
    Spline              = 59,
    AnimationBlock      = 60,

    /** @brief A single path, a reference, a display unit, an array edit */
    Path                = 100,
    Reference           = 101,
    Unit                = 102,
    ArrayEdit           = 103,
};

enum class EUSDSpecType : uint8
{
    Unknown            = 0,
    Attribute          = 1,
    Connection         = 2,
    Expression         = 3,
    Mapper             = 4,
    MapperArg          = 5,
    Prim               = 6,
    PseudoRoot         = 7,
    Relationship       = 8,
    RelationshipTarget = 9,
    Variant            = 10,
    VariantSet         = 11,
};

enum class EUSDSpecifier : uint8
{
    Def   = 0,
    Over  = 1,
    Class = 2,
};

enum class EUSDVariability : uint8
{
    Varying = 0,
    Uniform = 1,
};

enum class EUSDPermission : uint8
{
    Public  = 0,
    Private = 1,
};

enum class EUSDSplineText : uint8
{
    /** @brief The knots' value type: double, float, half or timecode */
    ValueType         = 0,
    /** @brief bezier or hermite */
    CurveType         = 1,
    /** @brief none, held, linear, sloped, loopRepeat, loopReset or loopOscillate */
    PreExtrapolation  = 2,
    PostExtrapolation = 3,
    Count             = 4,
};

enum class EUSDSplineNumber : uint8
{
    PreSlope         = 0,
    PostSlope        = 1,
    /** @brief A looping extrapolation's boundary time, NaN when it has none */
    PreLoopBoundary  = 2,
    PostLoopBoundary = 3,
    /** @brief 1 when the inner loop parameters below are set */
    HasInnerLoops    = 4,
    ProtoStart       = 5,
    ProtoEnd         = 6,
    NumPreLoops      = 7,
    NumPostLoops     = 8,
    ValueOffset      = 9,
    Count            = 10,
};

enum class EUSDKnotText : uint8
{
    /** @brief The interpolation to the next knot: none, held, linear or curve */
    NextInterpolation = 0,
    /** @brief none, custom or autoEase */
    PreTanAlgorithm   = 1,
    PostTanAlgorithm  = 2,
    Count             = 3,
};

enum class EUSDKnotNumber : uint8
{
    Time         = 0,
    Value        = 1,
    /** @brief 1 when the knot has a value before it, PreValue, besides its own */
    DualValued   = 2,
    PreValue     = 3,
    PreTanWidth  = 4,
    PreTanSlope  = 5,
    PostTanWidth = 6,
    PostTanSlope = 7,
    Count        = 8,
};

// A value's bytes, shared between copies of the value until one of them changes, so composing a stage that places the same arrays many
// times doesn't copy them each time
class FUSDBytes
{
public:
    FUSDBytes() = default;

    NODISCARD FORCEINLINE int32 Size() const
    {
        return Bytes ? Bytes->Size() : 0;
    }

    NODISCARD FORCEINLINE bool IsEmpty() const
    {
        return Size() == 0;
    }

    NODISCARD FORCEINLINE const uint8* Data() const
    {
        return Bytes ? Bytes->Data() : nullptr;
    }

    NODISCARD FORCEINLINE uint8* Data()
    {
        return GetMutable().Data();
    }

    NODISCARD FORCEINLINE const uint8& operator[](int32 Index) const
    {
        return (*Bytes)[Index];
    }

    NODISCARD FORCEINLINE uint8& operator[](int32 Index)
    {
        return GetMutable()[Index];
    }

    FORCEINLINE void Add(uint8 Byte)
    {
        GetMutable().Add(Byte);
    }

    FORCEINLINE void Append(const uint8* Source, int32 Count)
    {
        GetMutable().Append(Source, Count);
    }

    FORCEINLINE void Append(const FUSDBytes& Other)
    {
        if (!Other.IsEmpty())
        {
            const TArray<uint8> Copied = Other;
            GetMutable().Append(Copied);
        }
    }

    FORCEINLINE void Resize(int32 Count)
    {
        GetMutable().Resize(Count);
    }

    /** @brief The bytes to read, without copying them */
    FORCEINLINE operator const TArray<uint8>&() const
    {
        static const TArray<uint8> Empty;
        return Bytes ? *Bytes : Empty;
    }

    /** @brief The bytes to change, this value's own copy of them first when another value shares them */
    FORCEINLINE operator TArray<uint8>&()
    {
        return GetMutable();
    }

    FORCEINLINE FUSDBytes& operator=(TArray<uint8>&& Other)
    {
        Bytes = MakeSharedPtr<TArray<uint8>>(::Move(Other));
        return *this;
    }

private:
    FORCEINLINE TArray<uint8>& GetMutable()
    {
        if (!Bytes)
        {
            Bytes = MakeSharedPtr<TArray<uint8>>();
        }
        else if (!Bytes.IsUnique())
        {
            Bytes = MakeSharedPtr<TArray<uint8>>(*Bytes);
        }

        return *Bytes;
    }

    TSharedPtr<TArray<uint8>> Bytes;
};

struct FUSDValue
{
    EUSDValueType Type   = EUSDValueType::Invalid;
    bool          bArray = false;

    /** @brief Numbers, booleans and enums, each element's components in their type's little-endian bytes: halves as 16 bits, quaternions imaginary first, matrices row by row */
    FUSDBytes Data;

    /** @brief Strings, tokens, asset paths and paths */
    TArray<FString> Strings;

    /**
     * @brief The values a structure holds. How each structure uses Data, Strings and Children:
     * - Dictionary: Strings its keys, Children its values
     * - list ops: Data[0] is 1 when explicit, Children six arrays of items: explicit, added, prepended, appended, deleted and ordered
     * - Reference and Payload: Strings the asset path and prim path, Data the layer offset and scale as doubles, a reference's Children its
     *   custom data dictionary
     * - TimeSamples: Data the times as doubles, Children the values
     * - VariantSelectionMap and Relocates: Strings pairs of set and variant, or source and target
     * - LayerOffsetVector: Data pairs of offset and scale as doubles
     * - Spline: Strings as EUSDSplineText orders them, Data doubles as EUSDSplineNumber does, Children its knots in time order, each a Double
     *   array of the numbers EUSDKnotNumber orders with the names EUSDKnotText orders as Strings, and its custom data dictionary as Children
     * - ArrayEdit: Children its instructions as OpenUSD keeps them, each a Token naming it (write, insert, erase, minsize, resize, maxsize)
     *   with its operands as Children: an element literal, an index [n] as an Int64 array of one, the end being the lowest Int64, or a size as
     *   an Int64. A prepend is an insert at 0 and an append one at the end
     */
    TSharedPtr<TArray<FUSDValue>> Children;
};

struct FUSDField
{
    FString   Name;
    FUSDValue Value;
};

struct FUSDSpec
{
    FString           Path;
    EUSDSpecType      Type = EUSDSpecType::Unknown;
    TArray<FUSDField> Fields;
};

struct FUSDLayer
{
    TArray<FUSDSpec>     Specs;
    TMap<FString, int32> SpecIndices;

    /** @brief What reading the layer left out and why */
    TArray<FString> Warnings;
};

struct FUSDZEntry
{
    /** @brief The file's path inside the package, such as "Textures/Paint.png" */
    FString Name;

    /** @brief Where the file's bytes start in the package and how many there are, stored as USDZ requires */
    uint64  Offset = 0;
    uint64  Size   = 0;
};

// A USDZ package: a zip archive of uncompressed files, the first of them its root layer, read whole and kept to read files from
class FORMATUSD_API FUSDZPackage
{
public:
    /** @brief Read the package at Path and its directory; a compressed or encrypted file, which USDZ doesn't allow, is refused by name */
    bool Open(const FString& Path, FString& OutError);

    /** @brief The same from bytes already read */
    bool Open(TArray64<uint8>&& InBytes, FString& OutError);

    /** @return Returns the file at Name inside the package, matched exactly or else ignoring case, or nullptr */
    NODISCARD const FUSDZEntry* Find(const FString& Name) const;

    /** @brief Copy a file's bytes out of the package; false for one of 2 GB or more, which the other overload reads */
    bool Read(const FUSDZEntry& Entry, TArray<uint8>& OutBytes) const;

    /** @brief Copy a file's bytes of any size out of the package */
    bool Read(const FUSDZEntry& Entry, TArray64<uint8>& OutBytes) const;

    /** @return Returns the package's root layer, its first file, or nullptr when that isn't a USD layer */
    NODISCARD const FUSDZEntry* GetRootLayer() const;

    /** @return Returns every file in the package in the archive's order */
    FORCEINLINE const TArray<FUSDZEntry>& GetEntries() const
    {
        return Entries;
    }

private:
    TArray64<uint8>    Bytes;
    TArray<FUSDZEntry> Entries;
};

class FORMATUSD_API FUSDZPackageCache
{
public:
    /**
     * @brief Find the file a package path names, each package opened once: one inside a package, such as Car.usdz[Paint.png], or inside a
     * package in a package, such as Cars.usdz[Car.usdz[Paint.png]], and for a package's own path its root layer
     * @param Path The package path
     * @param OutPackage The package the file is in, kept as long as the cache is
     * @param OutPath The path with its package normalized and its file named as the package names it
     * @param OutError Why a package on the way can't be read, or has no root layer; empty when only the file is missing
     * @return Returns the file, or nullptr
     */
    const FUSDZEntry* Find(const FString& Path, const FUSDZPackage*& OutPackage, FString& OutPath, FString& OutError);

    /**
     * @brief A relative asset path that a layer inside a package authors made absolute as OpenUSD makes it: one starting with ./ or ../ beside
     * the layer, and another the first of beside the layer, beside the package's root layer and beside the package on disk where there's a
     * file, or else as it's written
     */
    FString Anchor(const FString& Path, const FString& LayerPath);

private:
    const FUSDZPackage* Open(const FString& Path, const FUSDZPackage* Outer, const FUSDZEntry* Entry, FString& OutError);

    TMap<FString, TSharedPtr<FUSDZPackage>> Packages;
    TMap<FString, FString>                  Errors;
};

class FMaterialXDocument;

struct FUSDComposeOptions
{
    /** @brief MaterialX's standard libraries, which a .mtlx layer's nodes are matched to their definitions in, as usdMtlx matches them */
    const FMaterialXDocument* MaterialXLibrary = nullptr;

    /** @brief A selection for each variant set by its name, which wins over the selections the stage authors for a set of that name */
    TMap<FString, FString> VariantSelections;

    /** @brief The selections to try in turn for a variant set nothing selects, as UsdStage's global variant fallbacks */
    TMap<FString, TArray<FString>> VariantFallbacks;

    /** @brief Compose payloads, as a stage opened with UsdStage::LoadAll does; without them, as with LoadNone, they're neither composed nor read */
    bool bLoadPayloads = true;
};

struct FUSDCompositionInfo
{
    /**
     * @brief The variant selections each prim's own variant arcs make, as UsdVariantSet::GetVariantSelection reads them: pairs of set and
     * variant, the strongest arc's for each set, fallbacks included. A prim without variant arcs of its own has no entry
     */
    TMap<FString, TArray<FString>> VariantSelections;

    /**
     * @brief Each instance's prototype, numbered from 0 in the order instances are composed: instances share one when Pcp's instance key
     * says they do, the arcs their indexes share and the variant selections they author being the same
     */
    TMap<FString, int32> InstancePrototypes;
    int32                NumPrototypes = 0;

    /**
     * @brief Every file composition read, as a normalized absolute path in the order it was first read: the root layer, every layer an
     * arc or clip reached, a package once for the layers in it, and the files a MaterialX layer includes
     */
    TArray<FString> Files;
};

struct FORMATUSD_API USD
{
    /** @return Returns true when the bytes start with the text format's header, #usda */
    NODISCARD static bool IsUSDA(const uint8* Data, uint64 Size);

    /** @return Returns true when the bytes start with the crate format's identifier, PXR-USDC */
    NODISCARD static bool IsUSDC(const uint8* Data, uint64 Size);

    /** @return Returns true when the bytes start as a zip archive's do, as a USDZ package's do */
    NODISCARD static bool IsUSDZ(const uint8* Data, uint64 Size);

    /**
     * @brief Split a package-relative path such as "Car.usdz[Textures/Paint.png]" into the package's path and the path inside it; a
     * package's own path splits with an empty inner path. False for a path that isn't in or of a package
     */
    static bool SplitPackagePath(const FString& Path, FString& OutPackage, FString& OutInner);

    /** @brief Read a layer in whichever of the two formats it's in */
    static bool Read(const uint8* Data, uint64 Size, FUSDLayer& OutLayer, FString& OutError);

    /**
     * @brief Read a text layer into its specs and fields as OpenUSD's text format parser makes them, every construct of its grammar
     * included; what isn't valid is refused with its line and what was expected in OutError
     */
    static bool ReadUSDA(const uint8* Data, uint64 Size, FUSDLayer& OutLayer, FString& OutError);

    /**
     * @brief Read a crate file, every version from 0.0.1 to 0.15.0, into the same specs and fields the text format gives; a newer version
     * or a value type this reader doesn't know is refused by name in OutError
     */
    static bool ReadUSDC(const uint8* Data, uint64 Size, FUSDLayer& OutLayer, FString& OutError);

    /**
     * @brief Compose the stage the layer at RootPath roots and flatten it into OutStage as UsdStage::Flatten writes one: sublayers,
     * references, payloads, inherits, specializes, implied classes, relocates, instancing and variant selections resolved as OpenUSD's Pcp
     * resolves them, each prim's fields and properties as the stage has them, paths and path expressions mapped into the stage's namespace,
     * a path expression composed over weaker ones where it says %_, asset paths anchored to the layers that author them and time samples
     * moved by their layer offsets and rates. Instances are composed in full rather than written as shared prototypes. A layer that can't be
     * read, a reference without a prim, an arc that makes a cycle and a relocate that conflicts are skipped with a warning in OutWarnings
     */
    static bool Compose(const FString& RootPath, const FUSDComposeOptions& Options, FUSDLayer& OutStage, TArray<FString>& OutWarnings, FString& OutError);

    /** @brief Compose as above and keep in OutInfo what the stage's prim indexes know that its flattened layer doesn't */
    static bool Compose(const FString& RootPath, const FUSDComposeOptions& Options, FUSDLayer& OutStage, FUSDCompositionInfo& OutInfo, TArray<FString>& OutWarnings,
                        FString& OutError);

    /** @brief Compose with no variant selections or fallbacks of the import's own */
    static bool Compose(const FString& RootPath, FUSDLayer& OutStage, TArray<FString>& OutWarnings, FString& OutError);

    /**
     * @brief Read a MaterialX document into a layer as usdMtlx's file format does: materials under /MaterialX/Materials referencing their
     * shaders in /MaterialX/Shaders, node graphs in /MaterialX/NodeGraphs referenced where they're connected, collections, material variants,
     * and looks as the LookVariant set of /ModelRoot; nodes matched to definitions in the document and then the standard library
     */
    static void ReadMaterialX(const FMaterialXDocument& Document, const FMaterialXDocument* StandardLibrary, FUSDLayer& OutLayer, TArray<FString>& OutWarnings);

    /** @return Returns the path of the prim above a prim on a flattened stage, / for one at the root */
    NODISCARD static FString GetParentPrimPath(const FString& Path);

    /**
     * @return Returns a relationship's targets as UsdRelationship::GetForwardedTargets gives them: a target that is a relationship itself is
     * replaced by its own targets, each relationship followed once and each target given once
     */
    NODISCARD static TArray<FString> GetForwardedTargets(const FUSDLayer& Stage, const FString& RelationshipPath);

    NODISCARD static const FUSDSpec* FindSpec(const FUSDLayer& Layer, const FString& Path);

    NODISCARD static const FUSDValue* FindField(const FUSDSpec& Spec, const CHAR_T* Name);

    /** @return Returns the bytes one component of a value of Type takes, 0 for a type that isn't numbers */
    NODISCARD static int32 GetComponentSize(EUSDValueType Type);

    /** @return Returns the components an element of Type has: 3 for a Vec3f, 4 for a quaternion, 16 for a Matrix4d */
    NODISCARD static int32 GetNumComponents(EUSDValueType Type);

    /** @return Returns how many elements a numeric value holds */
    NODISCARD static int32 GetNumElements(const FUSDValue& Value);

    /** @brief A component of a numeric value as a double: Index counts components across the elements */
    NODISCARD static double GetComponent(const FUSDValue& Value, int32 Index);

    /** @brief Every component of a numeric value as doubles, as GetComponent gives each */
    static void GetComponents(const FUSDValue& Value, TArray<double>& OutValues);

    /** @brief The value a spline gives at Time as OpenUSD's Ts evaluates it, in its value type's precision; false where it's blocked */
    static bool EvaluateSpline(const FUSDValue& Spline, double Time, double& OutValue);

    /**
     * @brief The value time samples give at Time as UsdStage resolves it: held at the samples' ends, and between two samples interpolated
     * linearly for the floating-point types (quaternions by slerp, arrays of one size) unless bHeld, held otherwise; false where it's blocked
     */
    static bool EvaluateTimeSamples(const FUSDValue& Samples, double Time, bool bHeld, FUSDValue& OutValue);

    /** @brief A flattened attribute's value at Time: from its time samples, else its spline, else its default; false when it has none */
    static bool GetValueAtTime(const FUSDSpec& Attribute, double Time, FUSDValue& OutValue, bool bHeld = false);
};
