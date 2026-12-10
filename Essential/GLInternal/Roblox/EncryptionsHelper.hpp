#pragma once

#include <cstdint>

template <typename T>
struct VMValue0
{
    T storage;

    T Get() const
    {
        return storage;
    }

    void Set(T value)
    {
        storage = value;
    }

    operator T() const { return Get(); }
};

template <typename T>
struct VMValue1
{
    uintptr_t storage;

    T Get() const
    {
        return reinterpret_cast<T>(storage - reinterpret_cast<uintptr_t>(this));
    }

    void Set(T value)
    {
        storage = reinterpret_cast<uintptr_t>(value) + reinterpret_cast<uintptr_t>(this);
    }

    operator T() const { return Get(); }
};

template <>
struct VMValue1<int>
{
    int storage;

    int Get() const
    {
        return storage - static_cast<int>(reinterpret_cast<uintptr_t>(this));
    }

    void Set(int value)
    {
        storage = value + static_cast<int>(reinterpret_cast<uintptr_t>(this));
    }

    operator int() const { return Get(); }
};

template <>
struct VMValue1<unsigned int>
{
    unsigned int storage;

    unsigned int Get() const
    {
        return storage - static_cast<unsigned int>(reinterpret_cast<uintptr_t>(this));
    }

    void Set(unsigned int value)
    {
        storage = value + static_cast<unsigned int>(reinterpret_cast<uintptr_t>(this));
    }

    operator unsigned int() const { return Get(); }
};

template <typename T>
struct VMValue2
{
    uintptr_t storage;

    T Get() const
    {
        return reinterpret_cast<T>(reinterpret_cast<uintptr_t>(this) - storage);
    }

    void Set(T value)
    {
        storage = reinterpret_cast<uintptr_t>(this) - reinterpret_cast<uintptr_t>(value);
    }

    operator T() const { return Get(); }
};

template <>
struct VMValue2<int>
{
    int storage;

    int Get() const
    {
        return static_cast<int>(reinterpret_cast<uintptr_t>(this)) - storage;
    }

    void Set(int value)
    {
        storage = static_cast<int>(reinterpret_cast<uintptr_t>(this)) - value;
    }

    operator int() const { return Get(); }
};

template <>
struct VMValue2<unsigned int>
{
    unsigned int storage;

    unsigned int Get() const
    {
        return static_cast<unsigned int>(reinterpret_cast<uintptr_t>(this)) - storage;
    }

    void Set(unsigned int value)
    {
        storage = static_cast<unsigned int>(reinterpret_cast<uintptr_t>(this)) - value;
    }

    operator unsigned int() const { return Get(); }
};

template <typename T>
struct VMValue3
{
    uintptr_t storage;

    T Get() const
    {
        return reinterpret_cast<T>(storage ^ reinterpret_cast<uintptr_t>(this));
    }

    void Set(T value)
    {
        storage = reinterpret_cast<uintptr_t>(value) ^ reinterpret_cast<uintptr_t>(this);
    }

    operator T() const { return Get(); }
};

template <>
struct VMValue3<int>
{
    int storage;

    int Get() const
    {
        return storage ^ static_cast<int>(reinterpret_cast<uintptr_t>(this));
    }

    void Set(int value)
    {
        storage = value ^ static_cast<int>(reinterpret_cast<uintptr_t>(this));
    }

    operator int() const { return Get(); }
};

template <>
struct VMValue3<unsigned int>
{
    unsigned int storage;

    unsigned int Get() const
    {
        return storage ^ static_cast<unsigned int>(reinterpret_cast<uintptr_t>(this));
    }

    void Set(unsigned int value)
    {
        storage = value ^ static_cast<unsigned int>(reinterpret_cast<uintptr_t>(this));
    }

    operator unsigned int() const { return Get(); }
};

template <typename T>
struct VMValue4
{
    uintptr_t storage;

    T Get() const
    {
        return reinterpret_cast<T>(storage + reinterpret_cast<uintptr_t>(this));
    }

    void Set(T value)
    {
        storage = reinterpret_cast<uintptr_t>(value) - reinterpret_cast<uintptr_t>(this);
    }

    operator T() const { return Get(); }
};

template <>
struct VMValue4<int>
{
    int storage;

    int Get() const
    {
        return storage + static_cast<int>(reinterpret_cast<uintptr_t>(this));
    }

    void Set(int value)
    {
        storage = value - static_cast<int>(reinterpret_cast<uintptr_t>(this));
    }

    operator int() const { return Get(); }
};

template <>
struct VMValue4<unsigned int>
{
    unsigned int storage;

    unsigned int Get() const
    {
        return storage + static_cast<unsigned int>(reinterpret_cast<uintptr_t>(this));
    }

    void Set(unsigned int value)
    {
        storage = value - static_cast<unsigned int>(reinterpret_cast<uintptr_t>(this));
    }

    operator unsigned int() const { return Get(); }
};
