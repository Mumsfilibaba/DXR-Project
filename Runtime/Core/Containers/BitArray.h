#pragma once
#include "Core/Containers/Iterator.h"
#include "Core/Containers/Allocators.h"
#include "Core/Memory/Memory.h"
#include "Core/Math/Math.h"
#include "Core/Templates/TypeTraits.h"
#include "Core/Templates/Bits.h"
#include "Core/Templates/BitReference.h"
#include "Core/Templates/ArrayContainer.h"

template<typename InIntegerType = uint32, typename InAllocatorType = TDefaultArrayAllocator<InIntegerType>>
class TBitArray
{
public:
    typedef int32 SizeType;
    static_assert(TIsUnsigned<InIntegerType>::Value, "BitArray must have an unsigned InIntegerType");

    using BitReferenceType      = TBitReference<InIntegerType>;
    using ConstBitReferenceType = TBitReference<const InIntegerType>;

    typedef TBitArrayIterator<TBitArray, InIntegerType>                    IteratorType;
    typedef TBitArrayIterator<const TBitArray, const InIntegerType>        ConstIteratorType;
    typedef TReverseBitArrayIterator<TBitArray, InIntegerType>             ReverseIteratorType;
    typedef TReverseBitArrayIterator<const TBitArray, const InIntegerType> ReverseConstIteratorType;

public:

    /** @brief Default constructor */
    TBitArray() = default;

    /**
     * @brief Constructor that sets the elements based on an integer
     * @param InValue Integer containing bits to set to the BitArray
     */
    FORCEINLINE explicit TBitArray(InIntegerType InValue)
        : Allocator()
        , NumBits(NumBitsPerInteger())
        , NumElements(0)
    {
        InitializeZeroed(NumBits);
        InIntegerType& Element = GetInteger(0);
        Element = InValue;
    }

    /**
     * @brief Constructor that sets the elements based on an integer
     * @param InValues Integers containing bits to set to the BitArray
     * @param NumValues Number of values in the input array
     */
    NOINLINE explicit TBitArray(const InIntegerType* InValues, SizeType NumValues)
        : Allocator()
        , NumBits(NumValues * NumBitsPerInteger())
        , NumElements(0)
    {
        InitializeZeroed(NumBits);

        for (SizeType Index = 0; Index < NumValues; ++Index)
        {
            InIntegerType& Element = GetInteger(Index);
            Element = InValues[Index];
        }
    }

    /**
     * @brief Constructor that sets a certain number of bits to specified value
     * @param bValue Value to set bits to
     * @param NumBits Number of bits to set
     */
    FORCEINLINE explicit TBitArray(SizeType InNumBits, bool bValue)
        : Allocator()
        , NumBits(InNumBits)
        , NumElements(0)
    {
        InitializeZeroed(NumBits);
        for (SizeType Index = 0; Index < InNumBits; Index++)
        {
            AssignBitUnchecked(Index, bValue);
        }
    }

    /**
     * @brief Constructor that creates a BitArray from a list of booleans indicating the sign of the bit
     * @param InitList Contains bools to indicate the sign of each bit
     */
    FORCEINLINE TBitArray(std::initializer_list<bool> InitList)
        : Allocator()
        , NumBits(ArrayContainer::Size(InitList))
        , NumElements(0)
    {
        InitializeZeroed(NumBits);
        
        SizeType Index = 0;
        for (bool bValue : InitList)
        {
            AssignBitUnchecked(Index++, bValue);
        }
    }

    /**
     * @brief Copy constructor
     * @param Other BitArray to copy from
     */
    FORCEINLINE TBitArray(const TBitArray& Other)
        : Allocator()
        , NumBits(Other.NumBits)
        , NumElements(0)
    {
        InitializeZeroed(NumBits);
        CopyFrom(Other);
    }

    /**
     * @brief Move constructor
     * @param Other BitArray to move from
     */ 
    FORCEINLINE TBitArray(TBitArray&& Other)
        : Allocator()
        , NumBits(Other.NumBits)
        , NumElements(Other.NumElements)
    {
        MoveFrom(::Move(Other));
    }

    /**
     * @brief Destructor
     */
    FORCEINLINE ~TBitArray()
    {
        Allocator.Free();
        NumBits     = 0;
        NumElements = 0;
    }

    /**
     * @brief Resets the all the bits to zero
     */
    FORCEINLINE void Reset()
    {
        Memory::Memset(Allocator.GetAllocation(), 0, CapacityInBytes());
    }

    /**
     * @brief Checks if an index is a valid index
     * @return Returns true if the index is valid
     */
    NODISCARD FORCEINLINE bool IsValidIndex(SizeType Index) const
    {
        return Index >= 0 && Index < NumBits;
    }

    /**
     * @brief Check if the array is empty
     * @return Returns true if the array is empty
     */
    NODISCARD FORCEINLINE bool IsEmpty() const
    {
        return NumBits == 0;
    }

    /**
     * @brief Add a new bit with the specified value
     * @param bValue Value of the new bit
     */
    void Add(const bool bValue)
    {
        Reserve(NumBits + 1);
        AssignBitUnchecked(NumBits, bValue);
        NumBits++;
    }

    /**
     * @brief Assign a value to a bit
     * @param BitPosition Position of the bit to set
     * @param bValue Value to assign to the bit
     */
    void AssignBit(SizeType BitPosition, const bool bValue)
    {
        CHECK(BitPosition < NumBits);
        AssignBitUnchecked(BitPosition, bValue);
    }

    /**
     * @brief Flips the bit at the position
     * @param BitPosition Position of the bit to set
     */
    FORCEINLINE void FlipBit(SizeType BitPosition)
    {
        CHECK(BitPosition < NumBits);
        const SizeType ElementIndex   = GetArrayIndexOfBit(BitPosition);
        const SizeType IndexInElement = GetIndexOfBitInArray(BitPosition);

        const InIntegerType Mask = CreateMaskForBit(IndexInElement);
        InIntegerType& Element = GetInteger(ElementIndex);
        Element ^= Mask;
    }

    /**
     * @brief Count the number of bits that are assigned
     * @return Returns the number of bits that are true
     */
    NODISCARD FORCEINLINE SizeType CountAssignedBits() const
    {
        SizeType BitCount = 0;
        for (SizeType Index = 0; Index < NumElements; ++Index)
        {
            const InIntegerType Element = GetInteger(Index);
            BitCount += static_cast<SizeType>(Bits::CountAssignedBits(Element));
        }

        return BitCount;
    }

    /**
     * @brief Check if any bit is set
     * @return Returns true if any bit is set
     */
    NODISCARD FORCEINLINE bool HasAnyBitSet() const
    {
        return CountAssignedBits() != 0;
    }

    /**
     * @brief Check if no bit is set
     * @return Returns true if no bit is set
     */
    NODISCARD FORCEINLINE bool HasNoBitSet() const
    {
        return CountAssignedBits() == 0;
    }

    /**
     * @brief Retrieve the most significant bit. Will return zero if no bits are set, check HasAnyBitSet.
     * @return Returns the index of the most significant bit
     */
    NODISCARD FORCEINLINE SizeType MostSignificant() const
    {
        SizeType Result = 0;
        for (SizeType Index = NumElements - 1; Index >= 0; --Index)
        {
            const InIntegerType Element = GetInteger(Index);
            if (Element)
            {
                const SizeType BitIndex = Bits::MostSignificant<SizeType>(Element);
                Result = BitIndex + (Index * NumBitsPerInteger());
                break;
            }
        }

        return Result;
    }

    /**
     * @brief Retrieve the least significant bit. Will return zero if no bits are set, check HasAnyBitSet.
     * @return Returns the index of the least significant bit
     */
    NODISCARD FORCEINLINE SizeType LeastSignificant() const
    {
        SizeType Result = 0;
        for (SizeType Index = 0; Index < NumElements; ++Index)
        {
            const InIntegerType Element = GetInteger(Index);
            if (Element)
            {
                const SizeType BitIndex = Bits::LeastSignificant<SizeType>(Element);
                Result = BitIndex + (Index * NumBitsPerInteger());
                break;
            }
        }

        return Result;
    }

    /**
     * @brief Insert a new bit with a certain value
     * @param BitPosition Position of the bit to set
     * @param bValue Value to assign to the bit
     */
    void Insert(SizeType BitPosition, const bool bValue)
    {
        CHECK(BitPosition <= NumBits);
        Reserve(NumBits + 1);
        BitshiftLeft_SimpleWithBitOffset(1, BitPosition);

        AssignBitUnchecked(BitPosition, bValue);
        NumBits++;
    }

    /**
     * @brief Remove a bit from the array
     * @param BitPosition Position of the bit to set
     */
    inline void Remove(SizeType BitPosition)
    {
        CHECK(BitPosition < NumBits);
        BitshiftRight_SimpleWithBitOffset(1, BitPosition);
        NumBits--;
    }

    /**
     * @brief Reserve a certain number of bits to be stored
     * @param NumBits Number of bits to be able to store
     */
    FORCEINLINE void Reserve(SizeType InNumBits)
    {
        const SizeType MaxBits = Capacity();
        if (InNumBits >= MaxBits)
        {
            const SizeType NewNumElements = GetNumIntegersRequiredForBits(InNumBits);
            Allocator.Realloc(NumElements, NewNumElements);

            InIntegerType* Array = Allocator.GetAllocation();
            for (SizeType Index = NumElements; Index < NewNumElements; ++Index)
            {
                Array[Index] = 0;
            }

            NumElements = NewNumElements;
        }
    }

    /**
     * @brief Resize the array to a certain number of bits
     * @param InNumBits New number of bits in the array
     */
    inline void Resize(SizeType InNumBits)
    {
        Reserve(InNumBits);
        NumBits = InNumBits;
        ClearUnusedBits();
    }

    /**
     * @brief Shrink the allocated array to fit the number of bits and remove unnecessary space
     */
    FORCEINLINE void Shrink()
    {
        const SizeType RequiredElements = GetNumIntegersRequiredForBits(NumBits);
        if (RequiredElements < NumElements)
        {
            Allocator.Realloc(NumElements, RequiredElements);
            NumElements = RequiredElements;
        }
    }

    /**
     * @brief Perform a bitwise AND between this and another BitArray
     * @param Other BitArray to perform bitwise AND with
     */
    FORCEINLINE void BitwiseAnd(const TBitArray& Other)
    {
        const SizeType Count = Math::Min<SizeType>(NumElements, Other.NumElements);
        for (SizeType Index = 0; Index < Count; Index++)
        {
            InIntegerType& Element = GetInteger(Index);
            Element &= Other.GetInteger(Index);
        }
    }

    /**
     * @brief Perform a bitwise OR between this and another BitArray
     * @param Other BitArray to perform bitwise OR with
     */
    FORCEINLINE void BitwiseOr(const TBitArray& Other)
    {
        const SizeType Count = Math::Min<SizeType>(NumElements, Other.NumElements);
        for (SizeType Index = 0; Index < Count; Index++)
        {
            InIntegerType& Element = GetInteger(Index);
            Element |= Other.GetInteger(Index);
        }

        ClearUnusedBits();
    }

    /**
     * @brief Perform a bitwise XOR between this and another BitArray
     * @param Other BitArray to perform bitwise XOR with
     */
    FORCEINLINE void BitwiseXor(const TBitArray& Other)
    {
        const SizeType Count = Math::Min<SizeType>(NumElements, Other.NumElements);
        for (SizeType Index = 0; Index < Count; Index++)
        {
            InIntegerType& Element = GetInteger(Index);
            Element ^= Other.GetInteger(Index);
        }

        ClearUnusedBits();
    }

    /**
     * @brief Perform a bitwise NOT on each bit in this BitArray
     * @param Other BitArray to perform bitwise XOR with
     */
    FORCEINLINE void BitwiseNot()
    {
        for (SizeType Index = 0; Index < NumElements; Index++)
        {
            InIntegerType& Element = GetInteger(Index);
            Element = ~Element;
        }

        ClearUnusedBits();
    }

    /**
     * @brief Perform a right BitShift
     * @param Steps Number of steps to shift
     */
    FORCEINLINE void BitshiftRight(SizeType Steps)
    {
        if (Steps && NumBits)
        {
            BitshiftRightUnchecked(Steps, 0);
        }
    }

    /**
     * @brief Perform a left BitShift
     * @param Steps Number of steps to shift
     */
    FORCEINLINE void BitshiftLeft(SizeType Steps)
    {
        if (Steps && NumBits)
        {
            BitshiftLeftUnchecked(Steps, 0);
            ClearUnusedBits();
        }
    }

    /**
     * @brief Retrieve the number of bits
     * @return Returns the number of bits in the array
     */
    NODISCARD FORCEINLINE SizeType Size() const
    {
        return NumBits;
    }

    /**
     * @brief Retrieve the number of integers used to store the bits
     * @return Returns the number of integers used to store the bits
     */
    NODISCARD FORCEINLINE SizeType IntegerSize() const
    {
        return NumElements;
    }

    /**
     * @brief Retrieve the maximum number of bits
     * @return Returns the maximum number of bits in the array
     */
    NODISCARD FORCEINLINE SizeType Capacity() const
    {
        return NumElements * NumBitsPerInteger();
    }

    /**
     * @brief Retrieve the capacity of the array in bytes
     * @return Returns the capacity of the array in bytes
     */
    NODISCARD FORCEINLINE SizeType CapacityInBytes() const
    {
        return NumElements * sizeof(InIntegerType);
    }

    /**
     * @brief Retrieve the data of the Array
     * @return Returns a pointer to the stored data
     */
    NODISCARD FORCEINLINE InIntegerType* Data()
    {
        return Allocator.GetAllocation();
    }

    /**
     * @brief Retrieve the data of the Array
     * @return Returns a pointer to the stored data
     */
    NODISCARD FORCEINLINE const InIntegerType* Data() const
    {
        return Allocator.GetAllocation();
    }

    /**
     * @brief Retrieve the allocator of the Array
     * @return Returns a reference to the allocator
     */
    NODISCARD FORCEINLINE InAllocatorType& GetAllocator()
    {
        return Allocator;
    }

    /**
     * @brief Retrieve the allocator of the Array
     * @return Returns a const reference to the allocator
     */
    NODISCARD FORCEINLINE const InAllocatorType& GetAllocator() const
    {
        return Allocator;
    }

public:

    /**
     * @brief Bitwise AND operator, perform a bitwise AND between this and another BitArray
     * @param RHS BitArray to perform bitwise AND with
     * @return Returns a reference to this BitArray
     */
    FORCEINLINE TBitArray& operator&=(const TBitArray& RHS)
    {
        BitwiseAnd(RHS);
        return *this;
    }

    /**
     * @brief Bitwise OR operator, perform a bitwise OR between this and another BitArray
     * @param RHS BitArray to perform bitwise OR with
     * @return Returns a reference to this BitArray
     */
    FORCEINLINE TBitArray& operator|=(const TBitArray& RHS)
    {
        BitwiseOr(RHS);
        return *this;
    }

    /**
     * @brief Bitwise XOR operator, perform a bitwise XOR between this and another BitArray
     * @param RHS BitArray to perform bitwise XOR with
     * @return Returns a reference to this BitArray
     */
    FORCEINLINE TBitArray& operator^=(const TBitArray& RHS)
    {
        BitwiseXor(RHS);
        return *this;
    }

    /**
     * @brief Perform a bitwise NOT on each bit in this BitArray
     * @param Other BitArray to perform bitwise XOR with
     */
    FORCEINLINE TBitArray operator~() const
    {
        TBitArray NewArray(*this);
        NewArray.BitwiseNot();
        return NewArray;
    }

    /**
     * @brief Perform a bitshift right
     * @param RHS Number of steps to bitshift
     * @return Returns a copy that is bitshifted to the right
     */
    FORCEINLINE TBitArray operator>>(SizeType RHS) const
    {
        TBitArray NewArray(*this);
        NewArray.BitshiftRight(RHS);
        return NewArray;
    }

    /**
     * @brief Perform a bitshift right
     * @param RHS Number of steps to bitshift
     * @return Returns a reference to this object
     */
    FORCEINLINE TBitArray& operator>>=(SizeType RHS)
    {
        BitshiftRight(RHS);
        return *this;
    }

    /**
     * @brief Perform a bitshift left
     * @param RHS Number of steps to bitshift
     * @return Returns a copy that is bitshifted to the left
     */
    FORCEINLINE TBitArray operator<<(SizeType RHS) const
    {
        TBitArray NewArray(*this);
        NewArray.BitshiftLeft(RHS);
        return NewArray;
    }

    /**
     * @brief Perform a bitshift left
     * @param RHS Number of steps to bitshift
     * @return Returns a reference to this object
     */
    FORCEINLINE TBitArray& operator<<=(SizeType RHS)
    {
        BitshiftLeft(RHS);
        return *this;
    }

    /**
     * @brief Retrieve a bit with a certain index
     * @param Index Index to the bit
     * @return Returns a BitReference to the specified bit
     */
    NODISCARD FORCEINLINE BitReferenceType operator[](SizeType BitIndex)
    {
        CHECK(IsValidIndex(BitIndex));
        const SizeType ElementIndex = GetArrayIndexOfBit(BitIndex);
        CHECK(ElementIndex < NumElements);

        InIntegerType& Element = GetInteger(ElementIndex);
        return BitReferenceType(Element, CreateMaskForBit(BitIndex));
    }

    /**
     * @brief Retrieve a bit with a certain index
     * @param Index Index to the bit
     * @return Returns a BitReference to the specified bit
     */
    NODISCARD FORCEINLINE const ConstBitReferenceType operator[](SizeType BitIndex) const
    {
        CHECK(IsValidIndex(BitIndex));
        const SizeType ElementIndex = GetArrayIndexOfBit(BitIndex);
        CHECK(ElementIndex < NumElements);

        const InIntegerType& Element = GetInteger(ElementIndex);
        return ConstBitReferenceType(Element, CreateMaskForBit(BitIndex));
    }

    /**
     * @brief Copy assignment operator
     * @param RHS BitArray to copy from
     * @return Returns a reference to this BitArray
     */
    FORCEINLINE TBitArray& operator=(const TBitArray& RHS)
    {
        CopyFrom(RHS);
        return *this;
    }

    /**
     * @brief Move assignment operator
     * @param RHS BitArray to move from
     * @return Returns a reference to this BitArray
     */
    FORCEINLINE TBitArray& operator=(TBitArray&& RHS)
    {
        MoveFrom(::Move(RHS));
        return *this;
    }

    /**
     * @brief Compare operator
     * @param RHS Right-hand side to compare
     * @return Returns true if the BitArrays are equal
     */
    template<typename OtherIntegerType, typename OtherAllocatorType>
    NODISCARD FORCEINLINE bool operator==(const TBitArray<OtherIntegerType, OtherAllocatorType>& RHS) const
    {
        return NumBits == RHS.Size() && Memory::Memcmp(Data(), RHS.Data(), (static_cast<uint64>(NumBits) + 7) / 8) == 0;
    }

    /**
     * @brief Compare operator
     * @param RHS Right-hand side to compare
     * @return Returns false if the BitArrays are equal
     */
    template<typename OtherIntegerType, typename OtherAllocatorType>
    NODISCARD FORCEINLINE bool operator!=(const TBitArray<OtherIntegerType, OtherAllocatorType>& RHS) const
    {
        return !(*this == RHS);
    }

public:

    /**
     * @brief Bitwise AND operator, perform a bitwise AND between this and another BitArray
     * @param LHS Left-hand side to bitwise AND with
     * @param RHS Right-hand side to bitwise AND with
     * @return Returns a BitArray with the result
     */
    NODISCARD friend FORCEINLINE TBitArray operator&(const TBitArray& LHS, const TBitArray& RHS)
    {
        TBitArray NewArray(LHS);
        NewArray.BitwiseAnd(RHS);
        return NewArray;
    }

    /**
     * @brief Bitwise OR operator, perform a bitwise OR between this and another BitArray
     * @param LHS Left-hand side to bitwise OR with
     * @param RHS Right-hand side to bitwise OR with
     * @return Returns a BitArray with the result
     */
    NODISCARD friend FORCEINLINE TBitArray operator|(const TBitArray& LHS, const TBitArray& RHS)
    {
        TBitArray NewArray(LHS);
        NewArray.BitwiseOr(RHS);
        return NewArray;
    }

    /**
     * @brief Bitwise XOR operator, perform a bitwise XOR between this and another BitArray
     * @param LHS Left-hand side to bitwise XOR with
     * @param RHS Right-hand side to bitwise XOR with
     * @return Returns a BitArray with the result
     */
    NODISCARD friend FORCEINLINE TBitArray operator^(const TBitArray& LHS, const TBitArray& RHS)
    {
        TBitArray NewArray(LHS);
        NewArray.BitwiseXor(RHS);
        return NewArray;
    }

public:

    /**
     * @brief Retrieve an iterator to the beginning of the array
     * @return A iterator that points to the first element
     */
    NODISCARD FORCEINLINE IteratorType Iterator()
    {
        return IteratorType(*this, 0);
    }

    /**
     * @brief Retrieve an iterator to the beginning of the array
     * @return A iterator that points to the first element
     */
    NODISCARD FORCEINLINE ConstIteratorType ConstIterator() const
    {
        return ConstIteratorType(*this, 0);
    }

    /**
     * @brief Retrieve a reverse-iterator to the end of the array
     * @return A reverse-iterator that points to the last element
     */
    NODISCARD FORCEINLINE ReverseIteratorType ReverseIterator()
    {
        return ReverseIteratorType(*this, NumBits);
    }

    /**
     * @brief Retrieve a reverse-iterator to the end of the array
     * @return A reverse-iterator that points to the last element
     */
    NODISCARD FORCEINLINE ReverseConstIteratorType ConstReverseIterator() const
    {
        return ReverseConstIteratorType(*this, NumBits);
    }

public:

    // STL Iterators
    NODISCARD FORCEINLINE IteratorType      begin()       { return Iterator(); }
    NODISCARD FORCEINLINE ConstIteratorType begin() const { return ConstIterator(); }

    NODISCARD FORCEINLINE IteratorType      end()       { return IteratorType(*this, NumBits); }
    NODISCARD FORCEINLINE ConstIteratorType end() const { return ConstIteratorType(*this, NumBits); }

public: 
    NODISCARD static constexpr SizeType NumBitsPerInteger()
    {
        return sizeof(InIntegerType) * 8;
    }

private:
    NODISCARD static constexpr SizeType GetArrayIndexOfBit(SizeType BitIndex)
    {
        return BitIndex / NumBitsPerInteger();
    }

    NODISCARD static constexpr SizeType GetIndexOfBitInArray(SizeType BitIndex)
    {
        return BitIndex % NumBitsPerInteger();
    }

    NODISCARD static constexpr InIntegerType CreateMaskForBit(SizeType BitIndex)
    {
        return InIntegerType(1) << GetIndexOfBitInArray(BitIndex);
    }

    NODISCARD static constexpr InIntegerType CreateMaskUpToBit(SizeType BitIndex)
    {
        return CreateMaskForBit(BitIndex) - 1;
    }

    NODISCARD static constexpr SizeType GetNumIntegersRequiredForBits(SizeType InNumBits)
    {
        return (InNumBits + (NumBitsPerInteger() - 1)) / NumBitsPerInteger();
    }

private:
    FORCEINLINE void InitializeZeroed(SizeType InNumBits)
    {
        const SizeType NewNumElements = GetNumIntegersRequiredForBits(InNumBits);
        Allocator.Realloc(NumElements, NewNumElements);
        NumElements = NewNumElements;
        Memory::Memzero(Allocator.GetAllocation(), CapacityInBytes());
    }

    FORCEINLINE void CopyFrom(const TBitArray& Other)
    {
        if (this != &Other)
        {
            InitializeZeroed(Other.NumBits);
            NumBits = Other.NumBits;
            Memory::Memcpy(Allocator.GetAllocation(), Other.Allocator.GetAllocation(), CapacityInBytes());
        }
    }

    FORCEINLINE void MoveFrom(TBitArray&& Other)
    {
        if (this != &Other)
        {
            Allocator.MoveFrom(::Move(Other.Allocator));
            NumBits     = Other.NumBits;
            NumElements = Other.NumElements;
            Other.NumBits     = 0;
            Other.NumElements = 0;
        }
    }

    FORCEINLINE void AssignBitUnchecked(SizeType BitPosition, const bool bValue)
    {
        const SizeType ElementIndex   = GetArrayIndexOfBit(BitPosition);
        const SizeType IndexInElement = GetIndexOfBitInArray(BitPosition);

        const InIntegerType Mask = CreateMaskForBit(IndexInElement);

        InIntegerType& Element = GetInteger(ElementIndex);
        if (bValue)
        {
            Element |= Mask;
        }
        else
        {
            Element &= ~Mask;
        }
    }

    FORCEINLINE void BitshiftRightUnchecked(SizeType Steps, SizeType StartBit = 0)
    {
        const SizeType StartElementIndex = GetArrayIndexOfBit(StartBit);
        InIntegerType* Array = Allocator.GetAllocation() + StartElementIndex;

        const SizeType RemainingElements = IntegerSize() - StartElementIndex;
        const SizeType RemainingBits     = NumBits - StartBit;
        if (Steps < RemainingBits)
        {
            // Mask value to ensure that we get zeros shifted in
            const InIntegerType StartValue  = *Array;
            const InIntegerType Mask        = CreateMaskUpToBit(StartBit);
            const InIntegerType InverseMask = ~Mask;
            *Array = (StartValue & InverseMask);

            const SizeType DiscardCount = Steps / NumBitsPerInteger();
            const SizeType RangeSize    = RemainingElements - DiscardCount;

            Memory::Memmove(Array, Array + DiscardCount, sizeof(InIntegerType) * RangeSize);
            Memory::Memzero(Array + RangeSize, sizeof(InIntegerType) * DiscardCount);

            BitshiftRight_Simple(Steps, StartElementIndex, RangeSize);

            const InIntegerType CurrentValue = *Array;
            *Array = (CurrentValue & InverseMask) | (StartValue & Mask);
        }
        else
        {
            Memory::Memzero(Array, RemainingElements * sizeof(InIntegerType));
        }
    }

    FORCEINLINE void BitshiftRight_Simple(SizeType Steps, SizeType StartElementIndex, SizeType ElementsToShift)
    {
        InIntegerType* Array = Allocator.GetAllocation() + StartElementIndex + ElementsToShift;
        const SizeType CurrShift = Steps % NumBitsPerInteger();
        const SizeType PrevShift = NumBitsPerInteger() - CurrShift;

        InIntegerType Previous = 0;
        while (ElementsToShift)
        {
            const InIntegerType Current = *(--Array);
            *(Array) = CurrShift ? (Current >> CurrShift) | (Previous << PrevShift) : Current;
            Previous = Current;
            ElementsToShift--;
        }
    }

    FORCEINLINE void BitshiftRight_SimpleWithBitOffset(SizeType Steps, SizeType BitPosition)
    {
        const SizeType StartElementIndex = GetArrayIndexOfBit(BitPosition);
        const SizeType ElementsToShift = NumElements - StartElementIndex;
        InIntegerType* Array = Allocator.GetAllocation() + StartElementIndex;

        // Mask value to ensure that we get zeros shifted in
        const InIntegerType StartValue  = *Array;
        const InIntegerType Mask        = CreateMaskUpToBit(BitPosition);
        const InIntegerType InverseMask = ~Mask;
        *Array = StartValue & InverseMask;

        BitshiftRight_Simple(Steps, StartElementIndex, ElementsToShift);

        const InIntegerType CurrentValue = *Array;
        *Array = (CurrentValue & InverseMask) | (StartValue & Mask);
    }

    FORCEINLINE void BitshiftLeftUnchecked(SizeType Steps, SizeType StartBit = 0)
    {
        const SizeType StartElementIndex = GetArrayIndexOfBit(StartBit);
        InIntegerType* Array = Allocator.GetAllocation() + StartElementIndex;

        const SizeType RemainingElements = IntegerSize() - StartElementIndex;
        const SizeType RemainingBits     = NumBits - StartBit;
        if (Steps < RemainingBits)
        {
            // Mask value to ensure that we get zeros shifted in
            const InIntegerType StartValue  = *Array;
            const InIntegerType Mask        = CreateMaskUpToBit(StartBit);
            const InIntegerType InverseMask = ~Mask;
            *Array = (StartValue & InverseMask);

            const SizeType DiscardCount = Steps / NumBitsPerInteger();
            const SizeType RangeSize    = RemainingElements - DiscardCount;

            Memory::Memmove(Array + DiscardCount, Array, sizeof(InIntegerType) * RangeSize);
            Memory::Memzero(Array, sizeof(InIntegerType) * DiscardCount);

            BitshiftLeft_Simple(Steps, StartElementIndex + DiscardCount, RangeSize);

            const InIntegerType CurrentValue = *Array;
            *Array = (CurrentValue & InverseMask) | (StartValue & Mask);
        }
        else
        {
            Memory::Memzero(Array, RemainingElements * sizeof(InIntegerType));
        }
    }

    FORCEINLINE void BitshiftLeft_Simple(SizeType Steps, SizeType StartElementIndex, SizeType ElementsToShift)
    {
        InIntegerType* Array = Allocator.GetAllocation() + StartElementIndex;
        const SizeType CurrShift = Steps % NumBitsPerInteger();
        const SizeType PrevShift = NumBitsPerInteger() - CurrShift;

        InIntegerType Previous = 0;
        while (ElementsToShift)
        {
            const InIntegerType Current = *Array;
            *(Array++) = CurrShift ? (Current << CurrShift) | (Previous >> PrevShift) : Current;
            Previous = Current;
            ElementsToShift--;
        }
    }

    FORCEINLINE void BitshiftLeft_SimpleWithBitOffset(SizeType Steps, SizeType BitPosition)
    {
        const SizeType StartElementIndex = GetArrayIndexOfBit(BitPosition);
        const SizeType ElementsToShift   = NumElements - StartElementIndex;
        InIntegerType* Array = Allocator.GetAllocation() + StartElementIndex;

        // Mask value to ensure that we get zeros shifted in
        const InIntegerType StartValue  = *Array;
        const InIntegerType Mask        = CreateMaskUpToBit(BitPosition);
        const InIntegerType InverseMask = ~Mask;
        *Array = StartValue & InverseMask;

        BitshiftLeft_Simple(Steps, StartElementIndex, ElementsToShift);

        const InIntegerType CurrentValue = *Array;
        *Array = (CurrentValue & InverseMask) | (StartValue & Mask);
    }

    // The bits past the last are kept zero, as counting, comparing and growing again go by whole integers or bytes
    FORCEINLINE void ClearUnusedBits()
    {
        const SizeType NumUsed = GetNumIntegersRequiredForBits(NumBits);
        if (GetIndexOfBitInArray(NumBits) != 0)
        {
            GetInteger(NumUsed - 1) &= CreateMaskUpToBit(NumBits);
        }

        Memory::Memzero(Allocator.GetAllocation() + NumUsed, sizeof(InIntegerType) * (NumElements - NumUsed));
    }

    NODISCARD FORCEINLINE InIntegerType& GetIntegerForBit(SizeType BitIndex)
    {
        const SizeType ElementIndex = GetArrayIndexOfBit(BitIndex);
        return GetInteger(ElementIndex);
    }

    NODISCARD FORCEINLINE const InIntegerType& GetIntegerForBit(SizeType BitIndex) const
    {
        const SizeType ElementIndex = GetArrayIndexOfBit(BitIndex);
        return GetInteger(ElementIndex);
    }

    NODISCARD FORCEINLINE InIntegerType& GetInteger(SizeType Index)
    {
        InIntegerType* Array = Allocator.GetAllocation();
        return Array[Index];
    }

    NODISCARD FORCEINLINE const InIntegerType& GetInteger(SizeType Index) const
    {
        const InIntegerType* Array = Allocator.GetAllocation();
        return Array[Index];
    }

private:
    InAllocatorType Allocator;
    SizeType        NumBits{ 0 };
    SizeType        NumElements{ 0 };
};

typedef TBitArray<uint8>  FBitArray8;
typedef TBitArray<uint16> FBitArray16;
typedef TBitArray<uint32> FBitArray32;
typedef TBitArray<uint64> FBitArray64;
typedef FBitArray32       FBitArray;
