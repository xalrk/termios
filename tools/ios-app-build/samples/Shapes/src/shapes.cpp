// C++ logic without the C++ standard library headers: classes with virtual
// functions, a class template, a lambda, new/delete, an exception and a
// static object with a constructor and destructor. The runtime support comes
// from libc++ and libc++abi on the device (sdk/usr/lib/libc++.tbd).
#include "shapes.h"

#include <stdio.h>
#include <string.h>

namespace {

struct Shape {
    virtual ~Shape() = default;
    virtual double area() const = 0;
    virtual const char *name() const = 0;
};

struct Circle final : Shape {
    explicit Circle(double radius) : radius(radius) {}
    double area() const override { return 3.141592653589793 * radius * radius; }
    const char *name() const override { return "circle"; }
    double radius;
};

struct Rectangle final : Shape {
    Rectangle(double width, double height) : width(width), height(height) {}
    double area() const override { return width * height; }
    const char *name() const override { return "rectangle"; }
    double width, height;
};

struct UnknownShape {
    const char *kind;
};

template <typename T>
class Vector {
public:
    Vector() = default;
    Vector(const Vector &) = delete;
    Vector &operator=(const Vector &) = delete;
    ~Vector() { delete[] items_; }

    void push(T value) {
        if (count_ == capacity_) {
            size_t grown = capacity_ ? capacity_ * 2 : 4;
            T *items = new T[grown];
            for (size_t i = 0; i < count_; i++)
                items[i] = items_[i];
            delete[] items_;
            items_ = items;
            capacity_ = grown;
        }
        items_[count_++] = value;
    }

    template <typename Less>
    void sort(Less less) {
        for (size_t i = 1; i < count_; i++)
            for (size_t j = i; j > 0 && less(items_[j], items_[j - 1]); j--) {
                T held = items_[j];
                items_[j] = items_[j - 1];
                items_[j - 1] = held;
            }
    }

    size_t size() const { return count_; }
    T &operator[](size_t index) { return items_[index]; }

private:
    T *items_ = nullptr;
    size_t count_ = 0;
    size_t capacity_ = 0;
};

Shape *make_shape(const char *kind, double a, double b) {
    if (strcmp(kind, "circle") == 0)
        return new Circle(a);
    if (strcmp(kind, "rectangle") == 0)
        return new Rectangle(a, b);
    throw UnknownShape{kind};
}

struct StartupCheck {
    StartupCheck() : ready(42) {}
    ~StartupCheck() { ready = 0; }
    int ready;
};

StartupCheck startup;

}  // namespace

extern "C" int shapes_report(char *out, size_t size) {
    Vector<Shape *> shapes;
    shapes.push(make_shape("rectangle", 3, 2));
    shapes.push(make_shape("circle", 2, 0));
    shapes.push(make_shape("rectangle", 1, 1));

    const char *rejected = "none";
    try {
        shapes.push(make_shape("hexagon", 1, 1));
    } catch (const UnknownShape &error) {
        rejected = error.kind;
    }

    shapes.sort([](Shape *a, Shape *b) { return a->area() > b->area(); });
    double total = 0;
    for (size_t i = 0; i < shapes.size(); i++)
        total += shapes[i]->area();
    snprintf(out, size, "%zu shapes, total area %.2f, largest %s, rejected %s, static init %d",
             shapes.size(), total, shapes[0]->name(), rejected, startup.ready);
    int ok = shapes.size() == 3 && strcmp(shapes[0]->name(), "circle") == 0 &&
             strcmp(rejected, "hexagon") == 0 && startup.ready == 42;
    for (size_t i = 0; i < shapes.size(); i++)
        delete shapes[i];
    return ok ? 0 : 1;
}
