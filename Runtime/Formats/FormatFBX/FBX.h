#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/Map.h"
#include "Core/Containers/String.h"
#include "Core/Containers/UniquePtr.h"
#include "Core/Templates/Utility/NonCopyable.h"

enum class EFBXPropertyType : uint8
{
    /** @brief Numbered as binary FBX codes them */
    Int8        = 'Z',
    Int16       = 'Y',
    Bool        = 'B',
    Char        = 'C',
    Int32       = 'I',
    Float       = 'F',
    Double      = 'D',
    Int64       = 'L',
    Raw         = 'R',
    String      = 'S',
    BoolArray   = 'b',
    ByteArray   = 'c',
    Int32Array  = 'i',
    Int64Array  = 'l',
    FloatArray  = 'f',
    DoubleArray = 'd',
};

struct FFBXProperty
{
    EFBXPropertyType Type = EFBXPropertyType::Int32;

    /** @brief A scalar's value: integers, bools and chars as they're stored, floats widened */
    int64  Integer = 0;
    double Number  = 0.0;

    /** @brief A string's, raw block's or array's bytes: the document's buffer holding them, where they start, how many, and an array's elements */
    int32  Buffer = 0;
    uint64 Offset = 0;
    uint64 Size   = 0;
    int64  Count  = 0;

    /** @brief A binary file's deflated array: Offset is where its StoredSize deflated bytes start in the file, and Size its inflated bytes */
    bool   bDeflated  = false;
    uint64 StoredSize = 0;
};

// A node of the tree: its properties are a run of the document's, and its children are linked from the first through each one's next
struct FFBXNode
{
    FString Name;
    int32   FirstProperty = 0;
    int32   NumProperties = 0;
    int32   Parent        = -1;
    int32   FirstChild    = -1;
    int32   LastChild     = -1;
    int32   NextSibling   = -1;
    int32   NumChildren   = 0;
};

// An FBX file as its tree of nodes, each with a name, typed properties and child nodes, read alike from binary FBX of every version and
// either byte order, and from ASCII FBX of versions 6 and 7
class FORMATFBX_API FFBXDocument : public FNonCopyable
{
public:
    NODISCARD static bool IsBinary(const uint8* Data, uint64 Size);

    /** @return Returns whether the bytes start as an ASCII FBX does, with an FBX comment or a header node */
    NODISCARD static bool IsASCII(const uint8* Data, uint64 Size);

    FFBXDocument();
    ~FFBXDocument();

    /**
     * @brief Read a whole file, binary or ASCII, which the document keeps; false with the reason, naming the offset or line and the node,
     * for one that's damaged or past the reader's limits
     */
    bool Read(TArray64<uint8>&& FileBytes, FString& OutError);

    /** @return Returns the first child of Parent with Name, or -1 */
    NODISCARD int32 FindChild(int32 Parent, const CHAR_T* Name) const;

    /** @return Returns a node's path from the root, such as "Objects > Geometry > Vertices" */
    NODISCARD FString GetNodePath(int32 Index) const;

    /**
     * @return Returns the bytes of a string, raw block or array, which stay valid as long as the document. A deflated array is inflated
     * on the first call and kept; GetArray inflates one each time instead, so the arrays a mesh is read from aren't kept
     */
    NODISCARD const uint8* GetBytes(const FFBXProperty& Property) const;

    /** @return Returns a string or raw block as text, its bytes as they are */
    NODISCARD FString GetString(const FFBXProperty& Property) const;

    /** @return Returns a scalar as an integer, floats truncated and held to its range, or 0 for a string or array */
    NODISCARD int64 GetInteger(const FFBXProperty& Property) const;

    /** @return Returns a scalar as a double, or 0 for a string or array */
    NODISCARD double GetNumber(const FFBXProperty& Property) const;

    /** @brief An array's elements, converted from whatever type it holds; false for a property that isn't an array */
    bool GetArray(const FFBXProperty& Property, TArray<double>& OutValues) const;
    bool GetArray(const FFBXProperty& Property, TArray<float>& OutValues) const;
    bool GetArray(const FFBXProperty& Property, TArray<int64>& OutValues) const;
    bool GetArray(const FFBXProperty& Property, TArray<int32>& OutValues) const;

    /** @brief The root holds the file's top-level nodes as its children, and has neither a name nor properties */
    NODISCARD FORCEINLINE const FFBXNode& GetRoot() const
    {
        return Nodes[0];
    }

    NODISCARD FORCEINLINE const FFBXNode& GetNode(int32 Index) const
    {
        return Nodes[Index];
    }

    NODISCARD FORCEINLINE int32 GetNumNodes() const
    {
        return Nodes.Size();
    }

    NODISCARD FORCEINLINE const FFBXProperty& GetProperty(const FFBXNode& Node, int32 Index) const
    {
        return Properties[Node.FirstProperty + Index];
    }

    NODISCARD FORCEINLINE int32 GetNumProperties() const
    {
        return Properties.Size();
    }

    /** @brief The version the file declares: a binary file's header, an ASCII file's FBXVersion or else its first comment */
    NODISCARD FORCEINLINE uint32 GetVersion() const
    {
        return Version;
    }

    NODISCARD FORCEINLINE bool IsBinaryFile() const
    {
        return bBinary;
    }

    /** @brief Whether a binary file ends with the footer FBX writes, and the version the footer repeats */
    NODISCARD FORCEINLINE bool HasFooter() const
    {
        return bHasFooter;
    }

    NODISCARD FORCEINLINE uint32 GetFooterVersion() const
    {
        return FooterVersion;
    }

private:
    friend class FFBXBinaryParser;
    friend class FFBXTextParser;

    template<typename ElementType>
    bool ConvertArray(const FFBXProperty& Property, TArray<ElementType>& OutValues) const;

    int32 AddNode(int32 Parent, const FString& Name);

    TArray<FFBXNode>      Nodes;
    TArray<FFBXProperty>  Properties;

    /** @brief The file's bytes first, then an ASCII file's strings and arrays, or a big-endian file's arrays turned around */
    TArray<TArray64<uint8>> Buffers;

    /** @brief The deflated arrays GetBytes has inflated, by where they start in the file */
    mutable TMap<uint64, TUniquePtr<TArray64<uint8>>> InflatedArrays;

    uint32 Version       = 0;
    uint32 FooterVersion = 0;
    bool   bBinary       = false;
    bool   bHasFooter    = false;
};
