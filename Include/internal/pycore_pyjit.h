#ifndef Py_INTERNAL_PYJIT_H
#define Py_INTERNAL_PYJIT_H
#ifdef __cplusplus
extern "C" {
#endif

/* Prototype of the API proposed in PEP 853 (An API for JIT compilers in
 * CPython), following the 24-Dec-2026 revision of the PEP.
 *
 * The PEP adds these names to the unstable API.  The prototype keeps the
 * declarations in an internal header because they depend on types that are
 * currently internal (_PyInterpreterFrame, _PyStackRef).
 *
 * Only tail-calling builds (--with-tail-call-interp) without the built-in
 * JIT, without Py_STATS and with the GIL are supported.
 */

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_structs.h"       // _PyStackRef
#include "pycore_typedefs.h"      // _PyInterpreterFrame

#include <stdbool.h>

/* "preserve none, must tail" calling convention used by all control
 * transfers. */
#if defined(_MSC_VER) && !defined(__clang__)
#  define _PyJIT_CC __preserve_none
#else
#  define _PyJIT_CC __attribute__((preserve_none))
#endif


/* --- Registering the JIT ------------------------------------------------ */

typedef void (*PyJIT_CodeDealloc)(char *machine_code);

typedef uint16_t (*PyJIT_Trigger)(
    PyThreadState *tstate,
    PyCodeObject *code,
    uint32_t byte_offset,
    _PyInterpreterFrame *frame);

typedef struct {
    const char *name; // Informational only
    uint16_t function_threshold;
    uint16_t back_edge_threshold;
    bool branch_counters;
    PyJIT_Trigger function_trigger;
    PyJIT_Trigger back_edge_trigger;
} PyJitSpec;

PyAPI_FUNC(int) PyJIT_Register(PyJitSpec *spec);
PyAPI_FUNC(void) PyJIT_Unregister(void);


/* --- Attaching and detaching machine code ------------------------------- */

typedef struct {
    PyObject_VAR_HEAD
    uint32_t vm_use1[2];
    void *vm_use2;
    void *machine_code;
    /* Data for the JIT goes here */
} PyJITCodeObject;

PyAPI_FUNC(int) PyJIT_AttachCode(
    PyCodeObject *code,
    uint32_t byte_offset,
    PyJITCodeObject *jit_code);

PyAPI_FUNC(int) PyJIT_AttachFunction(
    PyFunctionObject *func,
    PyJITCodeObject *jit_call);

PyAPI_FUNC(void) PyJIT_DetachCode(PyJITCodeObject *jit_code);


/* --- Transfer of control ------------------------------------------------ */

typedef PyObject *(_PyJIT_CC *py_jit_entry)(
    _PyInterpreterFrame *frame,
    _PyStackRef *stack_pointer,
    PyThreadState *tstate,
    _Py_CODEUNIT *next_instr,
    uintptr_t ignore1,
    uintptr_t ignore2);

PyAPI_FUNC(PyObject *) _PyJIT_CC PyJIT_ReenterInterpreter(
    _PyInterpreterFrame *frame,
    _PyStackRef *stack_pointer,
    PyThreadState *tstate,
    _Py_CODEUNIT *next_instr,
    uintptr_t progress,
    uintptr_t ignore);

PyAPI_FUNC(PyObject *) _PyJIT_CC PyJIT_Raise(
    _PyInterpreterFrame *frame,
    _PyStackRef *stack_pointer,
    PyThreadState *tstate,
    _Py_CODEUNIT *where,
    PyObject *exception,
    uintptr_t ignore);


/* --- Installing new interpreters ---------------------------------------- */

/* Deviation from the PEP: the PEP declares ``oparg`` as ``uintptr_t``; the
 * interpreter on main passes an ``int``, and the prototype keeps that. */
#define _Py_OPCODE_HANDLER_PARAMS \
    _PyInterpreterFrame *frame, \
    _PyStackRef *stack_pointer, \
    PyThreadState *tstate, \
    _Py_CODEUNIT *next_instr, \
    const void *dispatch_table, \
    int oparg
#define _Py_OPCODE_HANDLER_ARGS \
    frame, stack_pointer, tstate, next_instr, dispatch_table, oparg

typedef PyObject *(_PyJIT_CC *py_opcode_handler)(_Py_OPCODE_HANDLER_PARAMS);

#define Py_DEFAULT_INTERPRETER_DISPATCH_TABLE_ID 0
#define _PyJIT_MAX_DISPATCH_TABLES 8

PyAPI_FUNC(int) PyJIT_RegisterDispatchTable(
    PyInterpreterState *interp,
    const py_opcode_handler dispatch_table[256]);

PyAPI_FUNC(PyObject *) _PyJIT_CC PyJIT_SwitchDispatchTable(
    _PyInterpreterFrame *frame,
    _PyStackRef *stack_pointer,
    PyThreadState *tstate,
    _Py_CODEUNIT *next_instr,
    uintptr_t dispatch_table_id,
    uintptr_t ignore);

/* The PEP declares the return type as ``int``; as the function is tail
 * called from an opcode handler it has to return ``PyObject *``. */
PyAPI_FUNC(PyObject *) _PyJIT_CC PyJIT_RunOneInstruction(
    _PyInterpreterFrame *frame,
    _PyStackRef *stack_pointer,
    PyThreadState *tstate,
    _Py_CODEUNIT *next_instr,
    uintptr_t dispatch_table_id,
    uintptr_t oparg);

PyAPI_FUNC(int) PyJIT_SetDefaultDispatchTable(PyInterpreterState *interp, int ID);

/* Not in the PEP: returns the handlers of a registered dispatch table, so
 * that a replacement table can be made by copying the default one. */
PyAPI_FUNC(const py_opcode_handler *) _PyJIT_GetDispatchTable(
    PyInterpreterState *interp, int ID);


/* --- Internal ----------------------------------------------------------- */

// Kinds of attachment, stored in the low bits of PyJITCodeObject.vm_use1[0]
#define _PyJIT_ATTACHED_NONE 0
#define _PyJIT_ATTACHED_FUNCTION 1
#define _PyJIT_ATTACHED_CODE 2

// vm_use1[0]: kind | original opcode << 8 | original oparg << 16
// vm_use1[1]: byte offset of the instruction the code is attached to
// vm_use2:    borrowed pointer to the function or code object
#define _PyJIT_CODE_KIND(jc) ((jc)->vm_use1[0] & 0xff)
#define _PyJIT_CODE_OPCODE(jc) (((jc)->vm_use1[0] >> 8) & 0xff)
#define _PyJIT_CODE_OPARG(jc) (((jc)->vm_use1[0] >> 16) & 0xff)

// Called by RESUME_CHECK_JIT/JUMP_BACKWARD_JIT. Returns the new counter value.
// Exported for the copy of the interpreter in _testinternalcapi.
PyAPI_FUNC(uint16_t) _PyJIT_CallTrigger(
    PyThreadState *tstate,
    _PyInterpreterFrame *frame,
    _Py_CODEUNIT *instr,
    int is_resume);

// Detach all machine code attached to the bytecode of ``code``.
extern void _PyJIT_ClearCode(PyCodeObject *code);

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_PYJIT_H */
