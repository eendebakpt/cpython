/* C accelerator for copy.deepcopy(): copies atomic objects and exact lists,
   dicts and tuples, and calls __deepcopy__() and __reduce_ex__();
   everything else goes to copy._deepcopy_fallback(). */

#ifndef Py_BUILD_CORE_BUILTIN
#  define Py_BUILD_CORE_MODULE 1
#endif

#include "Python.h"
#include "pycore_critical_section.h"  // Py_BEGIN_CRITICAL_SECTION()
#include "pycore_list.h"              // _PyList_GetItemRef()
#include "pycore_dict.h"              // _PyDict_SetItem_Take2()
#include "pycore_moduleobject.h"      // _PyModule_GetState()
#include "pycore_object.h"            // _PyNone_Type, _PyNotImplemented_Type

#include "clinic/_copy.c.h"

/*[clinic input]
module _copy
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=b34c1b75f49dbfff]*/

typedef struct {
    PyObject *copy_module;        // the copy module
    PyObject *fallback;           // copy._deepcopy_fallback
    PyObject *deepcopy_dispatch;  // copy._deepcopy_dispatch
    PyObject *dispatch_table;     // copyreg.dispatch_table
} copy_state;

static inline copy_state *
get_copy_state(PyObject *module)
{
    void *state = _PyModule_GetState(module);
    assert(state != NULL);
    return (copy_state *)state;
}

static PyObject *do_deepcopy(PyObject *module, PyObject *x, PyObject *memo);

static PyObject *
deepcopy_fallback(PyObject *module, PyObject *x, PyObject *memo)
{
    copy_state *state = get_copy_state(module);
    PyObject *args[] = {x, memo};
    return PyObject_Vectorcall(state->fallback, args, 2, NULL);
}

// Same types as copy._atomic_types
static inline int
is_atomic(PyObject *x)
{
    PyTypeObject *tp = Py_TYPE(x);
    return (tp == &PyUnicode_Type
            || tp == &PyLong_Type
            || tp == &_PyNone_Type
            || tp == &PyFloat_Type
            || tp == &PyBool_Type
            || tp == &PyBytes_Type
            || tp == &PyType_Type
            || tp == &PyComplex_Type
            || tp == &PyFunction_Type
            || tp == &PyCFunction_Type
            || tp == &PyCode_Type
            || tp == &PyRange_Type
            || tp == &_PyWeakref_RefType
            || tp == &PyProperty_Type
            || tp == &PyEllipsis_Type
            || tp == &_PyNotImplemented_Type);
}

// Same as copy._keep_alive(): memo[id(memo)].append(x)
static int
memo_keep_alive(PyObject *memo, PyObject *x)
{
    PyObject *key = PyLong_FromVoidPtr(memo);
    if (key == NULL) {
        return -1;
    }
    PyObject *list;
    int rc = PyDict_GetItemRef(memo, key, &list);
    if (rc == 0) {
        list = PyList_New(0);
        if (list == NULL || PyDict_SetItem(memo, key, list) < 0) {
            Py_XDECREF(list);
            rc = -1;
        }
    }
    Py_DECREF(key);
    if (rc < 0) {
        return -1;
    }
    rc = PyList_Append(list, x);
    Py_DECREF(list);
    return rc;
}

static PyObject *
deepcopy_list(PyObject *module, PyObject *x, PyObject *memo, PyObject *key)
{
    PyObject *y = PyList_New(0);
    if (y == NULL) {
        return NULL;
    }
    if (PyDict_SetItem(memo, key, y) < 0) {
        goto error;
    }
    // As in copy.py, x is read while it is copied: copying an item can
    // change it.
    for (Py_ssize_t i = 0; ; i++) {
        PyObject *item = _PyList_GetItemRef((PyListObject *)x, i);
        if (item == NULL) {
            break;
        }
        PyObject *copy = do_deepcopy(module, item, memo);
        Py_DECREF(item);
        if (copy == NULL) {
            goto error;
        }
        int rc = PyList_Append(y, copy);
        Py_DECREF(copy);
        if (rc < 0) {
            goto error;
        }
    }
    return y;

error:
    Py_DECREF(y);
    return NULL;
}

// PyDict_Next() returning strong references, or -1 if the dict size changed.
static int
dict_next_ref(PyObject *d, Py_ssize_t *pos, Py_ssize_t size,
              PyObject **key, PyObject **value)
{
    int rc;
    Py_BEGIN_CRITICAL_SECTION(d);
    if (PyDict_GET_SIZE(d) != size) {
        PyErr_SetString(PyExc_RuntimeError,
                        "dictionary changed size during iteration");
        rc = -1;
    }
    else {
        rc = PyDict_Next(d, pos, key, value);
        if (rc) {
            Py_INCREF(*key);
            Py_INCREF(*value);
        }
    }
    Py_END_CRITICAL_SECTION();
    return rc;
}

static PyObject *
deepcopy_dict(PyObject *module, PyObject *x, PyObject *memo, PyObject *key)
{
    Py_ssize_t size = PyDict_Size(x);
    PyObject *y = _PyDict_NewPresized(size);
    if (y == NULL) {
        return NULL;
    }
    if (PyDict_SetItem(memo, key, y) < 0) {
        goto error;
    }
    Py_ssize_t pos = 0;
    PyObject *k, *v;
    int rc;
    while ((rc = dict_next_ref(x, &pos, size, &k, &v)) > 0) {
        PyObject *kc = do_deepcopy(module, k, memo);
        Py_DECREF(k);
        if (kc == NULL) {
            Py_DECREF(v);
            goto error;
        }
        PyObject *vc = do_deepcopy(module, v, memo);
        Py_DECREF(v);
        if (vc == NULL) {
            Py_DECREF(kc);
            goto error;
        }
        if (_PyDict_SetItem_Take2((PyDictObject *)y, kc, vc) < 0) {
            goto error;
        }
    }
    if (rc < 0) {
        goto error;
    }
    return y;

error:
    Py_DECREF(y);
    return NULL;
}

static PyObject *
deepcopy_tuple(PyObject *module, PyObject *x, PyObject *memo, PyObject *key)
{
    Py_ssize_t size = PyTuple_GET_SIZE(x);
    PyObject *y = PyTuple_New(size);
    if (y == NULL) {
        return NULL;
    }
    // y is hidden from the garbage collector and enters the memo only once
    // complete: an incomplete tuple must not be visible to Python code.
    PyObject_GC_UnTrack(y);
    int all_identical = 1;
    for (Py_ssize_t i = 0; i < size; i++) {
        PyObject *item = PyTuple_GET_ITEM(x, i);
        PyObject *copy = do_deepcopy(module, item, memo);
        if (copy == NULL) {
            Py_DECREF(y);
            return NULL;
        }
        if (copy != item) {
            all_identical = 0;
        }
        PyTuple_SET_ITEM(y, i, copy);
    }
    if (all_identical) {
        // As in copy.py, a tuple of atomic items is not copied nor memoized.
        Py_SETREF(y, Py_NewRef(x));
        return y;
    }
    // Copying an item may already have copied x (self-referencing tuple).
    PyObject *z;
    if (PyDict_GetItemRef(memo, key, &z) != 0) {
        Py_DECREF(y);
        return z;  // NULL on error
    }
    PyObject_GC_Track(y);
    if (PyDict_SetItem(memo, key, y) < 0) {
        Py_DECREF(y);
        return NULL;
    }
    return y;
}

// Copy an object that is not handled in C, as copy.py does.
static PyObject *
deepcopy_object(PyObject *module, PyObject *x, PyObject *memo, PyObject *key)
{
    copy_state *state = get_copy_state(module);
    PyObject *tp = (PyObject *)Py_TYPE(x);

    // Classes and types with a registered copier or reductor are left to
    // the Python implementation.
    int rc = PyType_Check(x);
    if (rc == 0) {
        rc = PySequence_Contains(state->deepcopy_dispatch, tp);
    }
    if (rc == 0) {
        rc = PySequence_Contains(state->dispatch_table, tp);
    }
    if (rc < 0) {
        return NULL;
    }
    if (rc) {
        return deepcopy_fallback(module, x, memo);
    }

    PyObject *y;
    PyObject *copier;
    if (PyObject_GetOptionalAttr(x, &_Py_ID(__deepcopy__), &copier) < 0) {
        return NULL;
    }
    if (copier != NULL && copier != Py_None) {
        y = PyObject_CallOneArg(copier, memo);
        Py_DECREF(copier);
    }
    else {
        Py_XDECREF(copier);
        PyObject *reductor;
        if (PyObject_GetOptionalAttr(x, &_Py_ID(__reduce_ex__), &reductor) < 0) {
            return NULL;
        }
        if (reductor == NULL || reductor == Py_None) {
            Py_XDECREF(reductor);
            return deepcopy_fallback(module, x, memo);
        }
        PyObject *protocol = PyLong_FromLong(4);
        if (protocol == NULL) {
            Py_DECREF(reductor);
            return NULL;
        }
        PyObject *rv = PyObject_CallOneArg(reductor, protocol);
        Py_DECREF(protocol);
        Py_DECREF(reductor);
        if (rv == NULL) {
            return NULL;
        }
        if (PyUnicode_Check(rv)) {
            y = Py_NewRef(x);
        }
        else {
            // copy._reconstruct(x, memo, *rv)
            y = NULL;
            PyObject *args = PyTuple_Pack(2, x, memo);
            PyObject *rv_tuple = PySequence_Tuple(rv);
            if (args != NULL && rv_tuple != NULL) {
                Py_SETREF(args, PySequence_Concat(args, rv_tuple));
            }
            else {
                Py_CLEAR(args);
            }
            Py_XDECREF(rv_tuple);
            if (args != NULL) {
                PyObject *reconstruct = PyObject_GetAttr(
                    state->copy_module, &_Py_ID(_reconstruct));
                if (reconstruct != NULL) {
                    y = PyObject_Call(reconstruct, args, NULL);
                    Py_DECREF(reconstruct);
                }
                Py_DECREF(args);
            }
        }
        Py_DECREF(rv);
    }

    if (y != NULL && y != x
        && (PyDict_SetItem(memo, key, y) < 0 || memo_keep_alive(memo, x) < 0))
    {
        Py_CLEAR(y);
    }
    return y;
}

static PyObject *
do_deepcopy(PyObject *module, PyObject *x, PyObject *memo)
{
    assert(PyDict_CheckExact(memo));

    if (is_atomic(x)) {
        return Py_NewRef(x);
    }

    PyObject *key = PyLong_FromVoidPtr(x);  // id(x)
    if (key == NULL) {
        return NULL;
    }

    PyObject *y;
    if (PyDict_GetItemRef(memo, key, &y) != 0) {
        Py_DECREF(key);
        return y;  // already copied, or NULL on error
    }

    PyTypeObject *tp = Py_TYPE(x);
    if (tp != &PyList_Type && tp != &PyDict_Type && tp != &PyTuple_Type) {
        y = deepcopy_object(module, x, memo, key);
        Py_DECREF(key);
        return y;
    }

    if (Py_EnterRecursiveCall(" in deepcopy")) {
        Py_DECREF(key);
        return NULL;
    }
    if (tp == &PyList_Type) {
        y = deepcopy_list(module, x, memo, key);
    }
    else if (tp == &PyDict_Type) {
        y = deepcopy_dict(module, x, memo, key);
    }
    else {
        y = deepcopy_tuple(module, x, memo, key);
    }
    Py_LeaveRecursiveCall();
    Py_DECREF(key);

    if (y != NULL && y != x && memo_keep_alive(memo, x) < 0) {
        Py_CLEAR(y);
    }
    return y;
}

/*[clinic input]
_copy.deepcopy

    x: object
    memo: object = None

Deep copy operation on arbitrary Python objects.

See the module's __doc__ string for more info.
[clinic start generated code]*/

static PyObject *
_copy_deepcopy_impl(PyObject *module, PyObject *x, PyObject *memo)
/*[clinic end generated code: output=825a9c8dd4bfc002 input=8a669d85dca14f27]*/
{
    if (is_atomic(x)) {
        return Py_NewRef(x);
    }
    if (memo == Py_None) {
        memo = PyDict_New();
        if (memo == NULL) {
            return NULL;
        }
        PyObject *y = do_deepcopy(module, x, memo);
        Py_DECREF(memo);
        return y;
    }
    if (!PyDict_CheckExact(memo)) {
        // copy.py accepts any mapping as memo
        return deepcopy_fallback(module, x, memo);
    }
    return do_deepcopy(module, x, memo);
}

static PyMethodDef copy_methods[] = {
    _COPY_DEEPCOPY_METHODDEF
    {NULL, NULL}
};

static int
copy_exec(PyObject *module)
{
    copy_state *state = get_copy_state(module);
    // Usually the partially initialized copy module, which imports _copy.
    state->copy_module = PyImport_ImportModule("copy");
    if (state->copy_module == NULL) {
        return -1;
    }
    state->fallback = PyObject_GetAttrString(state->copy_module,
                                             "_deepcopy_fallback");
    if (state->fallback == NULL) {
        return -1;
    }
    state->deepcopy_dispatch = PyObject_GetAttrString(state->copy_module,
                                                      "_deepcopy_dispatch");
    if (state->deepcopy_dispatch == NULL) {
        return -1;
    }
    state->dispatch_table = PyImport_ImportModuleAttrString("copyreg",
                                                            "dispatch_table");
    if (state->dispatch_table == NULL) {
        return -1;
    }
    return 0;
}

static int
copy_traverse(PyObject *module, visitproc visit, void *arg)
{
    copy_state *state = get_copy_state(module);
    Py_VISIT(state->copy_module);
    Py_VISIT(state->fallback);
    Py_VISIT(state->deepcopy_dispatch);
    Py_VISIT(state->dispatch_table);
    return 0;
}

static int
copy_clear(PyObject *module)
{
    copy_state *state = get_copy_state(module);
    Py_CLEAR(state->copy_module);
    Py_CLEAR(state->fallback);
    Py_CLEAR(state->deepcopy_dispatch);
    Py_CLEAR(state->dispatch_table);
    return 0;
}

static void
copy_free(void *module)
{
    (void)copy_clear((PyObject *)module);
}

static PyModuleDef_Slot copy_slots[] = {
    {Py_mod_exec, copy_exec},
    {Py_mod_multiple_interpreters, Py_MOD_PER_INTERPRETER_GIL_SUPPORTED},
    {Py_mod_gil, Py_MOD_GIL_NOT_USED},
    {0, NULL}
};

static struct PyModuleDef copy_module = {
    .m_base = PyModuleDef_HEAD_INIT,
    .m_name = "_copy",
    .m_doc = PyDoc_STR("C implementation of copy.deepcopy()"),
    .m_size = sizeof(copy_state),
    .m_methods = copy_methods,
    .m_slots = copy_slots,
    .m_traverse = copy_traverse,
    .m_clear = copy_clear,
    .m_free = copy_free,
};

PyMODINIT_FUNC
PyInit__copy(void)
{
    return PyModuleDef_Init(&copy_module);
}
