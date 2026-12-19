#pragma once
#include "Core/Containers/Map.h"
#include "SourceFormats/DoubleMatrix.h"
#include "SourceFormats/FBX.h"

// A property as Properties70, or version 6's Properties60, holds it: its name, type, label and flags, and its values, which are the
// document's properties of its node from FirstValue on
struct FFBXPropertyValue
{
    FString Name;
    FString Type;
    FString Label;
    FString Flags;
    int32   Node       = -1;
    int32   FirstValue = 0;
    int32   NumValues  = 0;
};

// The objects a connection joins, by index, with the property of the parent an "OP" or "PP" connection targets and the property of the
// child a "PO" or "PP" one starts from
struct FFBXConnection
{
    int32   Child  = -1;
    int32   Parent = -1;
    FString ParentProperty;
    FString ChildProperty;
};

struct FFBXObject
{
    /** @brief Its identifier, which version 6 doesn't write, so a version 6 object's is its index */
    int64   Id = 0;

    /** @brief Its name without the class: "Cube" from "Cube\x00\x01Model" or "Model::Cube" */
    FString Name;

    /** @brief Its node's name, such as "Model" or "Geometry", and its sub-class, such as "Mesh" or "LimbNode" */
    FString Class;
    FString SubClass;

    /** @brief Its node in the document, or -1 for the scene's root */
    int32 Node = -1;

    /** @brief The Definitions template its properties fall back on, or -1 */
    int32 Template = -1;

    TArray<FFBXPropertyValue> Properties;

    /** @brief The connections that join it to its parents, and to its children */
    TArray<int32> ParentConnections;
    TArray<int32> ChildConnections;
};

enum class EFBXInheritType : uint8
{
    /** @brief As FbxTransform::EInheritType: the parent's scale after the child's rotation, in the parent's space, or not at all */
    RrSs = 0,
    RSrs = 1,
    Rrs  = 2,
};

enum class EFBXRotationOrder : uint8
{
    /** @brief The axes in the order they're applied; spheric XYZ is applied as XYZ */
    XYZ        = 0,
    XZY        = 1,
    YZX        = 2,
    YXZ        = 3,
    ZXY        = 4,
    ZYX        = 5,
    SphericXYZ = 6,
};

// A model's transform as FbxNode keeps it, angles in degrees
struct FFBXTransform
{
    double Translation[3]          = { 0.0, 0.0, 0.0 };
    double Rotation[3]             = { 0.0, 0.0, 0.0 };
    double Scaling[3]              = { 1.0, 1.0, 1.0 };
    double PreRotation[3]          = { 0.0, 0.0, 0.0 };
    double PostRotation[3]         = { 0.0, 0.0, 0.0 };
    double RotationOffset[3]       = { 0.0, 0.0, 0.0 };
    double RotationPivot[3]        = { 0.0, 0.0, 0.0 };
    double ScalingOffset[3]        = { 0.0, 0.0, 0.0 };
    double ScalingPivot[3]         = { 0.0, 0.0, 0.0 };
    double GeometricTranslation[3] = { 0.0, 0.0, 0.0 };
    double GeometricRotation[3]    = { 0.0, 0.0, 0.0 };
    double GeometricScaling[3]     = { 1.0, 1.0, 1.0 };

    EFBXRotationOrder RotationOrder = EFBXRotationOrder::XYZ;
    EFBXInheritType   InheritType   = EFBXInheritType::RrSs;
};

struct FFBXGlobalSettings
{
    /** @brief The axes as 0 for X, 1 for Y and 2 for Z, each with a sign of 1 or -1, and the axes the file was authored with */
    int32 UpAxis             = 1;
    int32 UpAxisSign         = 1;
    int32 FrontAxis          = 2;
    int32 FrontAxisSign      = 1;
    int32 CoordAxis          = 0;
    int32 CoordAxisSign      = 1;
    int32 OriginalUpAxis     = -1;
    int32 OriginalUpAxisSign = 1;

    /** @brief Centimetres in a unit of the file, and of the file it was made from */
    double UnitScaleFactor         = 1.0;
    double OriginalUnitScaleFactor = 1.0;

    /** @brief FbxTime::EMode, the frames a second it gives, and the time span in the file's time units */
    int32  TimeMode        = 0;
    double CustomFrameRate = -1.0;
    double FrameRate       = 30.0;
    int64  TimeSpanStart   = 0;
    int64  TimeSpanStop    = 0;
    FString DefaultCamera;
};

// An FBX document as the objects it describes: their properties with Definitions templates as defaults, the connections between them,
// the global settings, and models' transforms. Version 6's objects, named rather than numbered and with a mesh's geometry inside its
// model, are read into the same objects, a mesh model getting a Geometry object of its own
class SOURCEFORMATS_API FFBXScene : public FNonCopyable
{
public:
    FFBXScene();
    ~FFBXScene();

    /** @brief Read a document's objects, which the scene keeps reading from; false with the reason for one that can't be made sense of */
    bool Read(const FFBXDocument& InDocument, FString& OutError);

    /** @return Returns the object with an identifier, or -1 */
    NODISCARD int32 FindObject(int64 Id) const;

    /** @return Returns a property of an object, its own or else its template's, or nullptr */
    NODISCARD const FFBXPropertyValue* FindProperty(const FFBXObject& Object, const CHAR_T* Name) const;

    /** @brief A property's value, or Default when the object and its template don't have it or it isn't a number */
    NODISCARD double GetNumber(const FFBXObject& Object, const CHAR_T* Name, double Default) const;
    NODISCARD int64 GetInteger(const FFBXObject& Object, const CHAR_T* Name, int64 Default) const;
    NODISCARD FString GetString(const FFBXObject& Object, const CHAR_T* Name, const CHAR_T* Default) const;

    /** @brief A property's first three values; false, leaving them, when there aren't three */
    bool GetVector(const FFBXObject& Object, const CHAR_T* Name, double (&InOutValues)[3]) const;

    /** @brief A value of a property, its Index-th */
    NODISCARD double GetValueNumber(const FFBXPropertyValue& Property, int32 Index) const;
    NODISCARD int64 GetValueInteger(const FFBXPropertyValue& Property, int32 Index) const;
    NODISCARD FString GetValueString(const FFBXPropertyValue& Property, int32 Index) const;

    /** @brief The objects connected below an object, of a class when Class isn't null, through a parent property when Property isn't null */
    void GetChildren(int32 Object, const CHAR_T* Class, const CHAR_T* Property, TArray<int32>& OutChildren) const;

    /** @brief The objects an object is connected below, of a class when Class isn't null */
    void GetParents(int32 Object, const CHAR_T* Class, TArray<int32>& OutParents) const;

    /** @return Returns the model a model hangs from, 0 for the root, or -1 for an object that isn't a model or hangs from none */
    NODISCARD int32 GetParentModel(int32 Object) const;

    /** @brief A model's transform components from its properties, those that RotationActive switches off left out when it's off */
    NODISCARD FFBXTransform GetTransform(const FFBXObject& Model) const;

    /** @brief A model's transform from its parent's, without its geometric transform, as FBX composes it for row vectors */
    NODISCARD static FDoubleMatrix ComputeLocalTransform(const FFBXTransform& Transform);

    /** @brief The geometric transform, which places a model's geometry but not its children */
    NODISCARD static FDoubleMatrix ComputeGeometricTransform(const FFBXTransform& Transform);

    /** @brief A model's transform to the scene's space as FbxNode::EvaluateGlobalTransform computes it at rest, its inherit type honoured */
    NODISCARD FDoubleMatrix ComputeWorldTransform(int32 Model) const;

    /** @brief Whether a model shows: its Visibility over a half, and its parent's too when it inherits visibility */
    NODISCARD bool IsVisible(int32 Model) const;

    NODISCARD FORCEINLINE const FFBXDocument& GetDocument() const
    {
        return *Document;
    }

    NODISCARD FORCEINLINE int32 GetNumObjects() const
    {
        return Objects.Size();
    }

    /** @brief Object 0 is the scene's root, the "RootNode" model, with identifier 0 */
    NODISCARD FORCEINLINE const FFBXObject& GetObject(int32 Index) const
    {
        return Objects[Index];
    }

    NODISCARD FORCEINLINE const TArray<FFBXConnection>& GetConnections() const
    {
        return Connections;
    }

    NODISCARD FORCEINLINE const FFBXGlobalSettings& GetGlobalSettings() const
    {
        return GlobalSettings;
    }

    /** @brief The file's time units in a second: 46186158000, or 141120000 from version 8000 and for 7700 files that opt into it */
    NODISCARD FORCEINLINE int64 GetTimeUnitsPerSecond() const
    {
        return TimeUnitsPerSecond;
    }

    /** @brief What was read in a way the file may not mean, such as a connection to an object it doesn't have */
    NODISCARD FORCEINLINE const TArray<FString>& GetWarnings() const
    {
        return Warnings;
    }

private:
    void ReadProperties(int32 Node, TArray<FFBXPropertyValue>& OutProperties) const;
    void ReadTemplates();
    void ReadObjects();
    void ReadConnections();
    void ReadGlobalSettings();
    void ReadTimeUnits();
    int32 FindTemplate(const FFBXObject& Object) const;
    int32 AddObject(int64 Id, const FString& FullName, const FString& SubClass, const FString& Class, int32 Node);
    int32 FindObjectByName(const FString& FullName) const;
    void Connect(int32 Child, int32 Parent, const FString& ChildProperty, const FString& ParentProperty);

    struct FTemplate
    {
        FString                   ObjectType;
        FString                   Name;
        TArray<FFBXPropertyValue> Properties;
    };

    const FFBXDocument*     Document = nullptr;
    TArray<FFBXObject>      Objects;
    TMap<int64, int32>      ObjectIndices;
    TMap<FString, int32>    ObjectNames;
    TArray<FFBXConnection>  Connections;
    TArray<FTemplate>       Templates;
    FFBXGlobalSettings      GlobalSettings;
    int64                   TimeUnitsPerSecond = 46186158000;
    TArray<FString>         Warnings;
};
