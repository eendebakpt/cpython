/* Prototype of the JIT API proposed in PEP 853.
 *
 * This file holds the parts of the API that do not transfer control:
 * registration, the triggers and attaching/detaching machine code.
 * The control transfer functions live in ceval.c, next to the opcode
 * handlers that they tail call.
 */

#include "Python.h"
#include "pycore_ceval.h"         // _PyEval_AddPendingCall()
#include "pycore_code.h"          // _PyCode_CODE()
#include "pycore_function.h"      // _PyFunction_Vectorcall
#include "pycore_interp.h"        // PyInterpreterState
#include "pycore_interpframe.h"   // _PyFrame_GetCode()
#include "pycore_opcode_metadata.h"  // _PyOpcode_Deopt
#include "pycore_pyjit.h"
#include "pycore_pystate.h"       // _PyInterpreterState_GET()


int
PyJIT_Register(PyJitSpec *spec)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
#if !_Py_TAIL_CALL_INTERP || defined(_Py_TIER2) || defined(Py_GIL_DISABLED) || defined(Py_STATS)
    PyErr_SetString(PyExc_RuntimeError,
                    "the JIT API prototype needs a tail-calling build "
                    "with the GIL and without the built-in JIT");
    return -1;
#else
    struct _pyjit_api_state *state = &interp->pyjit;
    if (state->registered) {
        PyErr_Format(PyExc_RuntimeError,
                     "a JIT is already registered: %s", state->name);
        return -1;
    }
    if ((spec->function_threshold && spec->function_trigger == NULL) ||
        (spec->back_edge_threshold && spec->back_edge_trigger == NULL))
    {
        PyErr_SetString(PyExc_ValueError,
                        "a non-zero threshold needs a trigger function");
        return -1;
    }
    state->name = spec->name;
    state->branch_counters = spec->branch_counters;
    state->function_trigger = (void *)spec->function_trigger;
    state->back_edge_trigger = (void *)spec->back_edge_trigger;
    // The specializer only looks at the thresholds, so set them last.
    state->function_threshold = spec->function_threshold;
    state->back_edge_threshold = spec->back_edge_threshold;
    state->registered = true;
    return 0;
#endif
}

void
PyJIT_Unregister(void)
{
    struct _pyjit_api_state *state = &_PyInterpreterState_GET()->pyjit;
    state->function_threshold = 0;
    state->back_edge_threshold = 0;
    state->function_trigger = NULL;
    state->back_edge_trigger = NULL;
    state->registered = false;
    state->name = NULL;
}

uint16_t
_PyJIT_CallTrigger(PyThreadState *tstate, _PyInterpreterFrame *frame,
                   _Py_CODEUNIT *instr, int is_resume)
{
    struct _pyjit_api_state *state = &tstate->interp->pyjit;
    PyJIT_Trigger trigger = (PyJIT_Trigger)(is_resume ? state->function_trigger
                                                      : state->back_edge_trigger);
    PyCodeObject *code = _PyFrame_GetCode(frame);
    uint8_t opcode = instr->op.code;
    uint16_t threshold = 0;
    if (trigger != NULL) {
        uint32_t byte_offset = (uint32_t)((char *)instr - (char *)_PyCode_CODE(code));
        threshold = trigger(tstate, code, byte_offset, frame);
    }
    if (threshold == 0 && instr->op.code == opcode) {
        // Counting is turned off: go back to the instruction without a counter.
        instr->op.code = is_resume ? RESUME_CHECK : JUMP_BACKWARD_NO_JIT;
    }
    return threshold;
}


/* Attaching machine code */

static int
check_unattached(PyJITCodeObject *jit_code)
{
    if (_PyJIT_CODE_KIND(jit_code) != _PyJIT_ATTACHED_NONE) {
        PyErr_SetString(PyExc_ValueError, "JIT code object is already attached");
        return -1;
    }
    if (jit_code->machine_code == NULL) {
        PyErr_SetString(PyExc_ValueError, "JIT code object has no machine code");
        return -1;
    }
    return 0;
}

int
PyJIT_AttachFunction(PyFunctionObject *func, PyJITCodeObject *jit_call)
{
    if (check_unattached(jit_call) < 0) {
        return -1;
    }
    if (func->func_jit_code != NULL) {
        PyErr_SetString(PyExc_ValueError, "function already has JIT code attached");
        return -1;
    }
    jit_call->vm_use1[0] = _PyJIT_ATTACHED_FUNCTION;
    jit_call->vm_use1[1] = 0;
    jit_call->vm_use2 = func;
    func->func_jit_code = Py_NewRef(jit_call);
    // Also resets the function version, which de-optimizes the specialized
    // calls that would otherwise bypass the vectorcall slot.
    PyFunction_SetVectorcall(func, (vectorcallfunc)jit_call->machine_code);
    return 0;
}

int
PyJIT_AttachCode(PyCodeObject *code, uint32_t byte_offset,
                 PyJITCodeObject *jit_code)
{
    if (check_unattached(jit_code) < 0) {
        return -1;
    }
    Py_ssize_t index = byte_offset / sizeof(_Py_CODEUNIT);
    if (byte_offset % sizeof(_Py_CODEUNIT) || index >= Py_SIZE(code)) {
        PyErr_SetString(PyExc_ValueError, "invalid bytecode offset");
        return -1;
    }
    _Py_CODEUNIT *instr = &_PyCode_CODE(code)[index];
    int opcode = instr->op.code;
    if (opcode == ENTER_EXECUTOR || opcode >= MIN_INSTRUMENTED_OPCODE
        || opcode == EXTENDED_ARG)
    {
        PyErr_SetString(PyExc_ValueError,
                        "cannot attach machine code to this instruction");
        return -1;
    }
    // The code object's executor array is reused to hold the JIT code objects.
    _PyExecutorArray *array = code->co_executors;
    int slot = -1;
    if (array != NULL) {
        for (int i = 0; i < array->size; i++) {
            if (array->executors[i] == NULL) {
                slot = i;
                break;
            }
        }
    }
    if (slot < 0) {
        int size = array ? array->size : 0;
        if (size >= 256) {
            PyErr_SetString(PyExc_ValueError,
                            "too much machine code attached to code object");
            return -1;
        }
        if (array == NULL || size == array->capacity) {
            int capacity = array ? array->capacity * 2 : 4;
            array = PyMem_Realloc(array, offsetof(_PyExecutorArray, executors)
                                         + sizeof(void *) * capacity);
            if (array == NULL) {
                PyErr_NoMemory();
                return -1;
            }
            array->capacity = capacity;
            array->size = size;
            code->co_executors = array;
        }
        slot = array->size++;
    }
    array->executors[slot] = (struct _PyExecutorObject *)Py_NewRef(jit_code);
    jit_code->vm_use1[0] = _PyJIT_ATTACHED_CODE
                           | ((uint32_t)opcode << 8)
                           | ((uint32_t)instr->op.arg << 16);
    jit_code->vm_use1[1] = byte_offset;
    jit_code->vm_use2 = code;
    instr->op.code = ENTER_EXECUTOR;
    instr->op.arg = slot;
    return 0;
}


/* Detaching machine code */

static int
decref_jit_code(void *arg)
{
    Py_DECREF((PyObject *)arg);
    return 0;
}

static void
decref_later(PyJITCodeObject *jit_code)
{
    // The machine code may be executing and the caller may be a watcher, so
    // the reference is dropped at the next safe point of the main thread.
    PyInterpreterState *interp = _PyInterpreterState_GET();
    if (_PyEval_AddPendingCall(interp, decref_jit_code, jit_code, 0)
        != _Py_ADD_PENDING_SUCCESS)
    {
        // Leak the object rather than risk freeing running code.
    }
}

void
PyJIT_DetachCode(PyJITCodeObject *jit_code)
{
    switch (_PyJIT_CODE_KIND(jit_code)) {
        case _PyJIT_ATTACHED_FUNCTION: {
            PyFunctionObject *func = (PyFunctionObject *)jit_code->vm_use2;
            assert(func->func_jit_code == (PyObject *)jit_code);
            func->func_jit_code = NULL;
            PyFunction_SetVectorcall(func, _PyFunction_Vectorcall);
            break;
        }
        case _PyJIT_ATTACHED_CODE: {
            PyCodeObject *code = (PyCodeObject *)jit_code->vm_use2;
            _Py_CODEUNIT *instr = (_Py_CODEUNIT *)(
                (char *)_PyCode_CODE(code) + jit_code->vm_use1[1]);
            assert(instr->op.code == ENTER_EXECUTOR);
            int slot = instr->op.arg;
            assert(code->co_executors->executors[slot] == (void *)jit_code);
            instr->op.code = _PyJIT_CODE_OPCODE(jit_code);
            instr->op.arg = _PyJIT_CODE_OPARG(jit_code);
            code->co_executors->executors[slot] = NULL;
            break;
        }
        default:
            return;
    }
    jit_code->vm_use1[0] = _PyJIT_ATTACHED_NONE;
    jit_code->vm_use2 = NULL;
    decref_later(jit_code);
}

void
_PyJIT_ClearCode(PyCodeObject *code)
{
    _PyExecutorArray *array = code->co_executors;
    if (array == NULL) {
        return;
    }
    for (int i = 0; i < array->size; i++) {
        if (array->executors[i] != NULL) {
            PyJIT_DetachCode((PyJITCodeObject *)array->executors[i]);
        }
    }
    PyMem_Free(array);
    code->co_executors = NULL;
}


/* Dispatch tables. The handlers themselves are in ceval.c */

int
PyJIT_RegisterDispatchTable(PyInterpreterState *interp,
                            const py_opcode_handler dispatch_table[256])
{
    struct _pyjit_api_state *state = &interp->pyjit;
    // ID 0 is the built-in interpreter.
    if (state->num_dispatch_tables + 1 >= _PyJIT_MAX_DISPATCH_TABLES) {
        PyErr_SetString(PyExc_RuntimeError, "too many dispatch tables");
        return -1;
    }
    int id = ++state->num_dispatch_tables;
    state->dispatch_tables[id] = dispatch_table;
    return id;
}

int
PyJIT_SetDefaultDispatchTable(PyInterpreterState *interp, int ID)
{
    struct _pyjit_api_state *state = &interp->pyjit;
    if (ID < 0 || ID > state->num_dispatch_tables) {
        PyErr_SetString(PyExc_ValueError, "unknown dispatch table");
        return -1;
    }
    // NULL selects the built-in table, see _PyEval_EvalFrameDefault().
    state->default_dispatch_table =
        ID == Py_DEFAULT_INTERPRETER_DISPATCH_TABLE_ID
            ? NULL : state->dispatch_tables[ID];
    return 0;
}
