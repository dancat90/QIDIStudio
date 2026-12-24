#pragma once

#include <cstddef>

#if defined(_WIN32)
  #define QIDI_OMC_CALL __cdecl
#else
  #define QIDI_OMC_CALL
#endif

extern "C" {

struct QIDIOMCPoint
{
    double x;
    double y;
    double z;
};

struct QIDIOMCTriangle
{
    size_t vertices[3];
};

struct QIDIOMCMesh
{
    const QIDIOMCPoint    *points;
    size_t                  point_count;
    const QIDIOMCTriangle *triangles;
    size_t                  triangle_count;
};

// One operand: the union of its meshes, e.g. the parts of one object.
struct QIDIOMCOperand
{
    const QIDIOMCMesh *meshes;
    size_t              mesh_count;
};

enum QIDIOMCOperation
{
    QIDI_OMC_UNION,
    QIDI_OMC_INTERSECTION,
    QIDI_OMC_SUBTRACTION
};

using QIDIOMCResultCallback = void(QIDI_OMC_CALL *)(
    const QIDIOMCPoint *,
    size_t,
    const QIDIOMCTriangle *,
    size_t,
    void *);

// Boolean of any number of operands in one pass. Union: inside any operand.
// Intersection: inside every operand. Subtraction: inside the first operand and
// outside all others.
// Returns true on success. The result callback is invoked synchronously.
bool QIDI_OMC_CALL qidi_omc_boolean_operands(
    const QIDIOMCOperand    *operands,
    size_t                    operand_count,
    QIDIOMCOperation         operation,
    QIDIOMCResultCallback    result_callback,
    void                     *user_data,
    char                     *error_message,
    size_t                    error_message_capacity);

// Two single-mesh operands; same as qidi_omc_boolean_operands.
bool QIDI_OMC_CALL qidi_omc_boolean(
    const QIDIOMCMesh       *first,
    const QIDIOMCMesh       *second,
    QIDIOMCOperation         operation,
    QIDIOMCResultCallback    result_callback,
    void                     *user_data,
    char                     *error_message,
    size_t                    error_message_capacity);

} // extern "C"

