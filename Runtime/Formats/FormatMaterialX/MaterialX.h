#pragma once
#include "Core/Containers/Array.h"
#include "Core/Containers/Map.h"
#include "Core/Containers/String.h"
#include "Core/Containers/UniquePtr.h"
#include "Core/Templates/Utility/NonCopyable.h"

// The class MaterialX gives an element, decided by its category when it's created: a category MaterialX doesn't know makes a node inside
// a graph and a generic element elsewhere, and changing a node's category later keeps it a node
enum class EMaterialXElementClass : uint8
{
    Generic,
    Document,
    Node,
    NodeGraph,
    NodeDef,
    Implementation,
    Variant,
    Input,
    Output,
    Token,
    Member,
    GeomProp,
    Property,
    PropertyAssign,
    TargetDef,
    AttributeDef,
    GeomPropDef,
    Backdrop,
    Collection,
    Comment,
    Newline,
    GeomInfo,
    Look,
    LookGroup,
    MaterialAssign,
    Visibility,
    PropertySet,
    PropertySetAssign,
    TypeDef,
    Unit,
    UnitDef,
    UnitTypeDef,
    VariantAssign,
    VariantSet,
};

class FMaterialXDocument;

class FORMATMATERIALX_API FMaterialXElement : public FNonCopyable
{
public:
    /** @return Returns the class MaterialX creates for a category it knows, or false for one it doesn't */
    static bool FindClassOfCategory(const FString& Category, EMaterialXElementClass& OutClass);

    /** @return Returns the category MaterialX gives a class, "materialx" for a document */
    NODISCARD static const CHAR_T* GetCategoryOfClass(EMaterialXElementClass Class);

    /** @return Returns the name of MaterialX's C++ class for a class, such as "Input" or "GenericElement" */
    NODISCARD static const CHAR_T* GetClassName(EMaterialXElementClass Class);

    FMaterialXElement(FMaterialXDocument& InDocument, FMaterialXElement* InParent, EMaterialXElementClass InClass, const FString& InCategory, const FString& InName);
    ~FMaterialXElement();

    /** @return Returns false when a sibling has the name already */
    bool SetName(const FString& InName);

    void SetCategory(const FString& InCategory);

    NODISCARD const FString& GetActiveSourceURI() const;

    NODISCARD bool HasAttribute(const FString& Attribute) const;

    /** @return Returns an attribute's value, or an empty string when it has none */
    NODISCARD const FString& GetAttribute(const FString& Attribute) const;

    void SetAttribute(const FString& Attribute, const FString& Value);
    void RemoveAttribute(const FString& Attribute);

    NODISCARD FMaterialXElement* GetChild(const FString& ChildName) const;

    /** @return Returns a child's position among its siblings, or -1 */
    NODISCARD int32 GetChildIndex(const FString& ChildName) const;

    void SetChildIndex(const FString& ChildName, int32 Index);

    /** @brief Adds a child of the class its category makes, named from the category when the name is empty; nullptr when the name is taken */
    FMaterialXElement* AddChildOfCategory(const FString& ChildCategory, FString ChildName);

    /** @brief Adds a child of a class with that class's category, as MaterialX's typed add functions do; nullptr when the name is taken */
    FMaterialXElement* AddChildOfClass(EMaterialXElementClass ChildClass, FString ChildName);

    /** @brief Replaces a child with one of another category in the same place, its attributes and children copied over */
    FMaterialXElement* ChangeChildCategory(FMaterialXElement* Child, const FString& ChildCategory);

    void RemoveChild(const FString& ChildName);

    /** @brief Copies another element's attributes, source and children into this one, skipping children whose names it has already */
    void CopyContentFrom(const FMaterialXElement& Source);

    /** @return Returns a name made valid, with its trailing number counted up until no child has it */
    NODISCARD FString CreateValidChildName(FString ChildName) const;

    /** @return Returns a name qualified with the nearest namespace above this element, unless it's qualified with it already */
    NODISCARD FString GetQualifiedName(const FString& InName) const;

    /** @return Returns the names from below the document down to this element, joined by slashes */
    NODISCARD FString GetNamePath() const;

    NODISCARD const FString& GetActiveFilePrefix() const;
    NODISCARD const FString& GetActiveGeomPrefix() const;
    NODISCARD const FString& GetActiveColorSpace() const;

    /** @return Returns the element its inherit attribute names, or nullptr */
    NODISCARD FMaterialXElement* GetInheritsFrom() const;

    /** @return Returns this element and the ones it inherits from in order, stopping where the category changes; false on a cycle */
    bool GetInheritance(TArray<const FMaterialXElement*>& OutElements) const;

    /** @return Returns the nearest element from this one up that's a node graph or a document */
    NODISCARD FMaterialXElement* GetAncestorGraph() const;

    /** @return Returns a child of a class by name, from the data library first at the document */
    NODISCARD FMaterialXElement* GetChildOfClass(EMaterialXElementClass ChildClass, const FString& ChildName) const;

    /** @return Returns the children of a class, with a category when one's given, the data library's first at the document */
    NODISCARD TArray<FMaterialXElement*> GetChildrenOfClass(EMaterialXElementClass ChildClass, const FString& ChildCategory = FString()) const;

    /** @return Returns the children that are value elements: inputs, outputs, tokens, members, geometric properties and properties */
    NODISCARD TArray<FMaterialXElement*> GetValueElements() const;

    /** @return Returns the children of any class, with a category when one's given, the data library's first at the document */
    NODISCARD TArray<FMaterialXElement*> GetAllChildren(const FString& ChildCategory = FString()) const;

    /** @return Returns a typed element's type; a node definition's comes from its outputs */
    NODISCARD const FString& GetType() const;

    /** @return Returns a value element's value with its file prefix and tokens applied, for filenames and geometry names */
    NODISCARD FString GetResolvedValueString(bool bFilePrefix = true) const;

    /** @return Returns the node a port connects to, following an input through its interface input and through outputs */
    NODISCARD FMaterialXElement* GetConnectedNode() const;

    /** @brief Connects a port to a node, removing its value, node graph and interface name, or disconnects it */
    void SetConnectedNode(const FMaterialXElement* Node);

    /** @return Returns the output a port connects to, in a node graph, on a node or at the document */
    NODISCARD FMaterialXElement* GetConnectedOutput() const;

    /** @return Returns the input of the enclosing graph an input's interface name refers to */
    NODISCARD FMaterialXElement* GetInterfaceInput() const;

    /** @return Returns an interface's inputs, outputs or tokens of its own, in order */
    NODISCARD TArray<FMaterialXElement*> GetInputs() const;
    NODISCARD TArray<FMaterialXElement*> GetOutputs() const;
    NODISCARD TArray<FMaterialXElement*> GetTokens() const;

    NODISCARD FMaterialXElement* GetInput(const FString& InputName) const;
    NODISCARD FMaterialXElement* GetOutput(const FString& OutputName) const;

    /** @return Returns an interface's inputs, outputs or value elements, its own first and then those it inherits, each name once */
    NODISCARD TArray<FMaterialXElement*> GetActiveInputs() const;
    NODISCARD TArray<FMaterialXElement*> GetActiveOutputs() const;
    NODISCARD TArray<FMaterialXElement*> GetActiveTokens() const;
    NODISCARD TArray<FMaterialXElement*> GetActiveValueElements() const;

    NODISCARD FMaterialXElement* GetActiveInput(const FString& InputName) const;
    NODISCARD FMaterialXElement* GetActiveOutput(const FString& OutputName) const;
    NODISCARD FMaterialXElement* GetActiveValueElement(const FString& ValueName) const;

    /** @return Returns an interface's version as major and minor numbers, 0.0 when it can't be read; a document without one is 1.39 */
    void GetVersionIntegers(int32& OutMajor, int32& OutMinor) const;

    /** @return Returns the definition of a node, a node graph or an implementation; a node is matched by category, type and inputs */
    NODISCARD FMaterialXElement* GetNodeDef(const FString& Target = FString(), bool bAllowRoughMatch = false) const;

    /** @return Returns the declaration an interface's inputs are checked against: a node's definition, or a node graph's */
    NODISCARD const FMaterialXElement* GetDeclaration(const FString& Target = FString()) const;

    /** @return Returns whether a node definition's version matches, or it's the default version and none is asked for */
    NODISCARD bool IsVersionCompatible(const FString& Version) const;

    /** @return Returns the ports connected to a node or node graph, by descending name */
    NODISCARD TArray<FMaterialXElement*> GetDownstreamPorts() const;

    /** @return Returns a graph's node by name */
    NODISCARD FMaterialXElement* GetNode(const FString& NodeName) const;

    NODISCARD FORCEINLINE bool IsTypedElement() const
    {
        return IsValueElement() || IsInterfaceElement() || Class == EMaterialXElementClass::TargetDef || Class == EMaterialXElementClass::AttributeDef
            || Class == EMaterialXElementClass::GeomPropDef;
    }

    NODISCARD FORCEINLINE bool IsValueElement() const
    {
        return IsPortElement() || Class == EMaterialXElementClass::Token || Class == EMaterialXElementClass::Member || Class == EMaterialXElementClass::GeomProp
            || Class == EMaterialXElementClass::Property || Class == EMaterialXElementClass::PropertyAssign;
    }

    NODISCARD FORCEINLINE bool IsPortElement() const
    {
        return Class == EMaterialXElementClass::Input || Class == EMaterialXElementClass::Output;
    }

    NODISCARD FORCEINLINE bool IsInterfaceElement() const
    {
        return IsGraphElement() || Class == EMaterialXElementClass::Node || Class == EMaterialXElementClass::NodeDef || Class == EMaterialXElementClass::Implementation
            || Class == EMaterialXElementClass::Variant;
    }

    NODISCARD FORCEINLINE bool IsGraphElement() const
    {
        return Class == EMaterialXElementClass::NodeGraph || Class == EMaterialXElementClass::Document;
    }

    NODISCARD FORCEINLINE bool IsGeomElement() const
    {
        return Class == EMaterialXElementClass::GeomInfo || Class == EMaterialXElementClass::MaterialAssign || Class == EMaterialXElementClass::Visibility
            || Class == EMaterialXElementClass::PropertySetAssign;
    }

    NODISCARD FORCEINLINE FMaterialXDocument& GetDocument() const
    {
        return *Document;
    }

    NODISCARD FORCEINLINE FMaterialXElement* GetParent() const
    {
        return Parent;
    }

    NODISCARD FORCEINLINE EMaterialXElementClass GetClass() const
    {
        return Class;
    }

    NODISCARD FORCEINLINE const FString& GetCategory() const
    {
        return Category;
    }

    NODISCARD FORCEINLINE const FString& GetName() const
    {
        return Name;
    }

    NODISCARD FORCEINLINE const FString& GetSourceURI() const
    {
        return SourceURI;
    }

    FORCEINLINE void SetSourceURI(const FString& InSourceURI)
    {
        SourceURI = InSourceURI;
    }

    NODISCARD FORCEINLINE const TArray<FString>& GetAttributeNames() const
    {
        return AttributeNames;
    }

    NODISCARD FORCEINLINE const TArray<TUniquePtr<FMaterialXElement>>& GetChildren() const
    {
        return Children;
    }

    NODISCARD FORCEINLINE const FString& GetValueString() const
    {
        return GetAttribute(TEXT("value"));
    }

    NODISCARD FORCEINLINE bool HasValue() const
    {
        return HasAttribute(TEXT("value"));
    }

private:
    void InvalidateCache() const;

    // Classes are bit masks of EMaterialXElementClass, standing in for the class MaterialX's typed lookups are templated on
    FMaterialXElement* FindChild(uint64 Classes, const FString& ChildName) const;
    TArray<FMaterialXElement*> FindChildren(uint64 Classes, const FString& ChildCategory) const;
    FMaterialXElement* FindActive(uint64 Classes, const FString& ChildName) const;
    TArray<FMaterialXElement*> GatherActive(uint64 Classes, bool bUniqueNames) const;

    bool HasExactInputMatch(const FMaterialXElement& Declaration) const;
    FMaterialXElement* FindConnectedNode(int32 Depth) const;
    FMaterialXElement* ResolveNameReference(uint64 Classes, const FString& Reference, const FMaterialXElement* Scope = nullptr) const;

    FMaterialXDocument* Document;
    FMaterialXElement*  Parent;
    EMaterialXElementClass Class;

    FString Category;
    FString Name;
    FString SourceURI;

    // Attributes in the order they were first set, as MaterialX keeps them
    TArray<FString> AttributeNames;
    TArray<FString> AttributeValues;

    TArray<TUniquePtr<FMaterialXElement>> Children;
    TMap<FString, FMaterialXElement*>     ChildMap;
};

// A MaterialX document as MaterialX 1.39.4 holds one: the element tree under a root of class Document, the libraries its xi:include
// elements name imported into it, and older versions upgraded as MaterialX upgrades them
class FORMATMATERIALX_API FMaterialXDocument : public FNonCopyable
{
public:
    /**
     * @brief Read a .mtlx file as MaterialX's readFromXmlFile does: found through the search paths, with its xi:include libraries read
     * from its own folder and the search paths and imported first, and upgraded to 1.39. Anything MaterialX refuses is refused with its reason
     */
    static bool ReadFile(const FString& Filename, const TArray<FString>& SearchPaths, FMaterialXDocument& OutDocument, FString& OutError);

    /** @brief Read a document from memory, its xi:include libraries found through the search paths */
    static bool Read(const uint8* Data, uint64 Size, const TArray<FString>& SearchPaths, FMaterialXDocument& OutDocument, FString& OutError);

    FMaterialXDocument();
    ~FMaterialXDocument();

    /** @brief Copies a library's top-level elements in under their qualified names, skipping names taken, with the library's prefixes */
    bool ImportLibrary(const FMaterialXDocument& Library, FString& OutError);

    /** @brief Upgrades a document of version 1.22 to 1.38 to 1.39 as MaterialX's upgradeVersion does */
    bool UpgradeVersion(FString& OutError);

    /**
     * @brief Resolve every filename's file prefix and tokens into its value, a prefix left off an absolute path, and take the file prefixes
     * away, as MaterialX's flattenFilenames does without search paths
     */
    void FlattenFilenames();

    /** @return Returns the node definitions whose node is a name, the data library's first */
    NODISCARD TArray<FMaterialXElement*> GetMatchingNodeDefs(const FString& NodeName) const;

    /** @return Returns the ports whose node name or node graph is a name */
    NODISCARD TArray<FMaterialXElement*> GetMatchingPorts(const FString& NodeName) const;

    /** @return Returns the node graphs and implementations for a node definition, the data library's first */
    NODISCARD TArray<FMaterialXElement*> GetMatchingImplementations(const FString& NodeDefName) const;

    NODISCARD FORCEINLINE FMaterialXElement& GetRoot() const
    {
        return *Root;
    }

    /** @brief Sets a document whose definitions are looked up before this one's, as MaterialX's data library is */
    FORCEINLINE void SetDataLibrary(const FMaterialXDocument* InDataLibrary)
    {
        DataLibrary = InDataLibrary;
        bCacheValid = false;
    }

    NODISCARD FORCEINLINE const FMaterialXDocument* GetDataLibrary() const
    {
        return DataLibrary;
    }

    /** @return Returns the files its xi:include elements read, includes of includes too, as they were found */
    NODISCARD FORCEINLINE const TArray<FString>& GetIncludedFiles() const
    {
        return IncludedFiles;
    }

    FORCEINLINE void InvalidateCache()
    {
        bCacheValid = false;
    }

private:
    friend class FMaterialXElement;
    friend class FMaterialXReader;

    void RefreshCache() const;

    // Keeps an element taken out of the tree alive until the document goes, as MaterialX's shared pointers keep one for its holders
    FORCEINLINE void Retire(TUniquePtr<FMaterialXElement>&& Element)
    {
        Retired.Add(::Move(Element));
    }

    TUniquePtr<FMaterialXElement>         Root;
    TArray<TUniquePtr<FMaterialXElement>> Retired;
    TArray<FString>                       IncludedFiles;
    const FMaterialXDocument*             DataLibrary = nullptr;

    mutable bool bCacheValid = false;
    mutable TMap<FString, TArray<FMaterialXElement*>> PortCache;
    mutable TMap<FString, TArray<FMaterialXElement*>> NodeDefCache;
    mutable TMap<FString, TArray<FMaterialXElement*>> ImplementationCache;
};
