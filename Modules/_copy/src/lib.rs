//! Accelerator for `copy.deepcopy()`.
//!
//! Atomic objects and exact lists, dicts and tuples are copied here;
//! everything else goes to `copy._deepcopy_fallback()`, the pure Python
//! implementation.
//!
//! The safe Rust API for CPython (see `RUST_API.md`) does not exist yet, so
//! this module is written against the raw `cpython-sys` bindings.  The
//! `Owned`, `RecursionGuard` and `with_critical_section` helpers below are the
//! small part of such an API that this module needs.

use std::cell::UnsafeCell;
use std::ffi::{CStr, c_char, c_int, c_void};
use std::mem;
use std::ptr::{self, NonNull};
use std::sync::atomic::{AtomicIsize, Ordering};

use cpython_sys::_Py_NoneStruct;
use cpython_sys::_PyDict_GetItemRef_KnownHash;
use cpython_sys::_PyDict_NewPresized;
use cpython_sys::_PyDict_SetItem_KnownHash;
use cpython_sys::_PyDict_SetItem_Take2;
use cpython_sys::_PyNone_Type;
use cpython_sys::_PyNotImplemented_Type;
use cpython_sys::_PyWeakref_RefType;
use cpython_sys::METH_FASTCALL;
use cpython_sys::METH_KEYWORDS;
use cpython_sys::Py_EnterRecursiveCall;
use cpython_sys::Py_LeaveRecursiveCall;
use cpython_sys::Py_TPFLAGS_TYPE_SUBCLASS;
use cpython_sys::Py_hash_t;
use cpython_sys::Py_ssize_t;
use cpython_sys::PyBool_Type;
use cpython_sys::PyBytes_Type;
use cpython_sys::PyCFunction_Type;
use cpython_sys::PyCode_Type;
use cpython_sys::PyComplex_Type;
use cpython_sys::PyDict_GetItemRef;
use cpython_sys::PyDict_New;
use cpython_sys::PyDict_Next;
use cpython_sys::PyDict_SetItem;
use cpython_sys::PyDict_Size;
use cpython_sys::PyDict_Type;
use cpython_sys::PyDictObject;
use cpython_sys::PyEllipsis_Type;
use cpython_sys::PyErr_Format;
use cpython_sys::PyErr_SetString;
use cpython_sys::PyExc_RuntimeError;
use cpython_sys::PyExc_TypeError;
use cpython_sys::PyFloat_Type;
use cpython_sys::PyFunction_Type;
use cpython_sys::PyImport_ImportModule;
use cpython_sys::PyList_Append;
use cpython_sys::PyList_GetItemRef;
use cpython_sys::PyList_GetSlice;
use cpython_sys::PyList_New;
use cpython_sys::PyList_SetItem;
use cpython_sys::PyList_Type;
use cpython_sys::PyLong_FromVoidPtr;
use cpython_sys::PyLong_Type;
use cpython_sys::PyMethodDef;
use cpython_sys::PyMethodDefFuncPointer;
use cpython_sys::PyModuleDef;
use cpython_sys::PyModuleDef_HEAD_INIT;
use cpython_sys::PyModuleDef_Init;
use cpython_sys::PyModuleDef_Slot;
use cpython_sys::PyModuleObject;
use cpython_sys::PyObject;
use cpython_sys::PyObject_Hash;
use cpython_sys::PyObject_VectorcallMethod;
use cpython_sys::PyProperty_Type;
use cpython_sys::PyRange_Type;
use cpython_sys::PyTuple_New;
use cpython_sys::PyTuple_Type;
use cpython_sys::PyTupleObject;
use cpython_sys::PyType_GetFlags;
use cpython_sys::PyType_Type;
use cpython_sys::PyTypeObject;
use cpython_sys::PyUnicode_EqualToUTF8;
use cpython_sys::PyUnicode_InternFromString;
use cpython_sys::PyUnicode_Type;
use cpython_sys::PyVarObject;
use cpython_sys::visitproc;

// Slot IDs and values are function-like macros in the C headers, which
// bindgen does not translate.  See Include/slots_generated.h and
// Include/moduleobject.h.
const PY_MOD_EXEC: c_int = 85;
const PY_MOD_MULTIPLE_INTERPRETERS: c_int = 86;
const PY_MOD_GIL: c_int = 87;
const PY_MOD_PER_INTERPRETER_GIL_SUPPORTED: *mut c_void = ptr::without_provenance_mut(2);
const PY_MOD_GIL_NOT_USED: *mut c_void = ptr::without_provenance_mut(1);

/// Marker for "a Python exception is set on the current thread".
#[derive(Debug)]
struct PyErr;

type PyResult<T> = Result<T, PyErr>;

// ---------------------------------------------------------------------------
// Counterparts of the inline functions and macros of the C API.
//
// These are `static inline` in the headers, so bindgen does not generate
// them and they have to be kept in sync with the C definitions by hand.

/// `Py_INCREF()`
///
/// # Safety
/// `op` must point to a live object and the thread must be attached.
#[inline(always)]
unsafe fn incref(op: *mut PyObject) {
    #[cfg(all(not(py_gil_disabled), not(py_debug), target_pointer_width = "64"))]
    {
        // SAFETY: `op` is a live object.  On 64-bit default builds the
        // reference count is a plain u32 protected by the GIL; immortal
        // objects are left alone (see Include/refcount.h).
        unsafe {
            let refcnt = &raw mut (*op).__bindgen_anon_1.__bindgen_anon_1.ob_refcnt;
            let cur = *refcnt;
            if cur < cpython_sys::_Py_IMMORTAL_INITIAL_REFCNT {
                *refcnt = cur + 1;
            }
        }
    }
    #[cfg(not(all(not(py_gil_disabled), not(py_debug), target_pointer_width = "64")))]
    {
        // SAFETY: `op` is a live object.
        unsafe { cpython_sys::Py_IncRef(op) }
    }
}

/// `Py_DECREF()`
///
/// # Safety
/// `op` must point to a live object, the caller must own a reference to it
/// and the thread must be attached.
#[inline(always)]
unsafe fn decref(op: *mut PyObject) {
    #[cfg(all(not(py_gil_disabled), not(py_debug), target_pointer_width = "64"))]
    {
        // SAFETY: as for `incref()`.  The sign bit of the 32-bit reference
        // count marks immortal objects.
        unsafe {
            let refcnt = &raw mut (*op).__bindgen_anon_1.__bindgen_anon_1.ob_refcnt;
            let cur = *refcnt;
            if (cur as i32) < 0 {
                return;
            }
            *refcnt = cur - 1;
            if cur == 1 {
                cpython_sys::_Py_Dealloc(op);
            }
        }
    }
    #[cfg(not(all(not(py_gil_disabled), not(py_debug), target_pointer_width = "64")))]
    {
        // SAFETY: the caller owns a reference to the live object `op`.
        unsafe { cpython_sys::Py_DecRef(op) }
    }
}

/// `Py_TYPE()`
///
/// # Safety
/// `op` must point to a live object.
#[inline(always)]
unsafe fn py_type(op: *mut PyObject) -> *mut PyTypeObject {
    // SAFETY: `op` is a live object.
    unsafe { (*op).ob_type }
}

/// `Py_SIZE()`, for lists and tuples.
///
/// # Safety
/// `op` must point to a live list or tuple.
#[inline(always)]
unsafe fn py_size(op: *mut PyObject) -> Py_ssize_t {
    // SAFETY: lists and tuples start with a `PyVarObject`.  The size of a
    // list can be changed by another thread in the free-threaded build, so
    // it is read with a relaxed atomic load as the C macro does.
    unsafe {
        let size = &raw mut (*op.cast::<PyVarObject>()).ob_size;
        AtomicIsize::from_ptr(size).load(Ordering::Relaxed)
    }
}

/// `PyTuple_GET_ITEM()`, returns a borrowed reference.
///
/// # Safety
/// `tuple` must point to a live tuple and `0 <= index < len(tuple)`.
#[inline(always)]
unsafe fn tuple_get_item(tuple: *mut PyObject, index: Py_ssize_t) -> *mut PyObject {
    // SAFETY: `index` is in bounds, and tuple items are immutable.
    unsafe {
        let items = (&raw mut (*tuple.cast::<PyTupleObject>()).ob_item).cast::<*mut PyObject>();
        *items.offset(index)
    }
}

/// `PyTuple_SET_ITEM()`, steals the reference to `item`.
///
/// # Safety
/// `tuple` must be a new tuple not yet visible to other code, the slot at
/// `index` must be in bounds and empty.
#[inline(always)]
unsafe fn tuple_set_item(tuple: *mut PyObject, index: Py_ssize_t, item: Owned) {
    // SAFETY: `index` is in bounds and the tuple is exclusively ours.
    unsafe {
        let items = (&raw mut (*tuple.cast::<PyTupleObject>()).ob_item).cast::<*mut PyObject>();
        *items.offset(index) = item.into_raw();
    }
}

/// `Py_BEGIN_CRITICAL_SECTION(op)` ... `Py_END_CRITICAL_SECTION()`
///
/// A `PyCriticalSection` is linked into the thread state by address, so it
/// must not move while it is active.  Running the body as a closure keeps it
/// pinned to this stack frame.
///
/// # Safety
/// `op` must point to a live object and the thread must be attached.
#[inline(always)]
unsafe fn with_critical_section<R>(op: *mut PyObject, body: impl FnOnce() -> R) -> R {
    #[cfg(py_gil_disabled)]
    {
        let mut section = mem::MaybeUninit::<cpython_sys::PyCriticalSection>::uninit();
        // SAFETY: `op` is a live object and `section` stays at this address
        // until it is ended.  A panic in `body` aborts the process when it
        // reaches the `extern "C"` entry point, so the section cannot be
        // left active while this frame unwinds into Python.
        unsafe { cpython_sys::PyCriticalSection_Begin(section.as_mut_ptr(), op) };
        let result = body();
        // SAFETY: `section` was begun above.
        unsafe { cpython_sys::PyCriticalSection_End(section.as_mut_ptr()) };
        result
    }
    #[cfg(not(py_gil_disabled))]
    {
        let _ = op;
        body()
    }
}

// ---------------------------------------------------------------------------
// Minimal object handles

/// An owned (strong) reference to a Python object.
///
/// Values of this type only exist while the thread is attached: they are
/// created and dropped inside calls made by the interpreter.
struct Owned(NonNull<PyObject>);

impl Owned {
    /// Take ownership of a new reference returned by the C API, treating
    /// `NULL` as "exception set".
    ///
    /// # Safety
    /// `ptr` must be `NULL` with an exception set, or a reference owned by
    /// the caller.
    #[inline(always)]
    unsafe fn from_owned_ptr(ptr: *mut PyObject) -> PyResult<Self> {
        NonNull::new(ptr).map(Self).ok_or(PyErr)
    }

    /// Create a new reference to `ptr`.
    ///
    /// # Safety
    /// `ptr` must point to a live object.
    #[inline(always)]
    unsafe fn from_borrowed_ptr(ptr: *mut PyObject) -> Self {
        // SAFETY: `ptr` is a live object, hence not `NULL`.
        unsafe {
            incref(ptr);
            Self(NonNull::new_unchecked(ptr))
        }
    }

    #[inline(always)]
    fn as_ptr(&self) -> *mut PyObject {
        self.0.as_ptr()
    }

    /// Give up ownership, for C APIs that steal a reference and for return
    /// values.
    #[inline(always)]
    fn into_raw(self) -> *mut PyObject {
        let ptr = self.0.as_ptr();
        mem::forget(self);
        ptr
    }
}

impl Drop for Owned {
    #[inline(always)]
    fn drop(&mut self) {
        // SAFETY: `self` owns a reference and the thread is attached (see
        // the type documentation).
        unsafe { decref(self.0.as_ptr()) }
    }
}

/// Convert the result of a function into the form the interpreter expects.
#[inline(always)]
fn into_return_value(result: PyResult<Owned>) -> *mut PyObject {
    match result {
        Ok(object) => object.into_raw(),
        Err(PyErr) => ptr::null_mut(),
    }
}

/// `Py_EnterRecursiveCall()` paired with `Py_LeaveRecursiveCall()`.
struct RecursionGuard;

impl RecursionGuard {
    /// # Safety
    /// The thread must be attached, and stay attached until the guard is
    /// dropped.
    #[inline(always)]
    unsafe fn enter(context: &'static CStr) -> PyResult<Self> {
        // SAFETY: the thread is attached and `context` is NUL-terminated.
        if unsafe { Py_EnterRecursiveCall(context.as_ptr()) } != 0 {
            return Err(PyErr);
        }
        Ok(Self)
    }
}

impl Drop for RecursionGuard {
    #[inline(always)]
    fn drop(&mut self) {
        // SAFETY: pairs with the `Py_EnterRecursiveCall()` in `enter()`.
        unsafe { Py_LeaveRecursiveCall() }
    }
}

// ---------------------------------------------------------------------------
// deepcopy

/// Module state.  The interpreter allocates it zero-initialized.
#[repr(C)]
struct CopyState {
    /// The `copy` module.
    copy_module: *mut PyObject,
    /// The interned string `"_deepcopy_fallback"`.
    str_fallback: *mut PyObject,
}

/// `_PyModule_GetState()`
///
/// # Safety
/// `module` must point to a live `_copy` module object.
#[inline(always)]
unsafe fn get_copy_state(module: *mut PyObject) -> *mut CopyState {
    // SAFETY: `module` is a module object, and its state has the size of a
    // `CopyState` (see `COPY_MODULE`).
    unsafe { (*module.cast::<PyModuleObject>()).md_state.cast() }
}

/// Same types as `copy._atomic_types`.
///
/// # Safety
/// `x` must point to a live object.
#[inline(always)]
unsafe fn is_atomic(x: *mut PyObject) -> bool {
    // SAFETY: `x` is a live object; only the addresses of the static type
    // objects are taken.
    unsafe {
        let tp = py_type(x);
        tp == &raw mut PyUnicode_Type
            || tp == &raw mut PyLong_Type
            || tp == &raw mut _PyNone_Type
            || tp == &raw mut PyFloat_Type
            || tp == &raw mut PyBool_Type
            || tp == &raw mut PyBytes_Type
            || tp == &raw mut PyType_Type
            || tp == &raw mut PyComplex_Type
            || tp == &raw mut PyFunction_Type
            || tp == &raw mut PyCFunction_Type
            || tp == &raw mut PyCode_Type
            || tp == &raw mut PyRange_Type
            || tp == &raw mut _PyWeakref_RefType
            || tp == &raw mut PyProperty_Type
            || tp == &raw mut PyEllipsis_Type
            || tp == &raw mut _PyNotImplemented_Type
    }
}

/// The key of an object in the memo, `id(x)`, with its hash.
struct MemoKey {
    id: Owned,
    hash: Py_hash_t,
}

/// One `deepcopy()` call: the memo and what is needed to reach the Python
/// implementation.
///
/// All pointers are borrowed from the caller of `deepcopy()` and from the
/// module state, which outlive the call.  `memo` is an exact dict.
struct Copier {
    copy_module: *mut PyObject,
    str_fallback: *mut PyObject,
    memo: *mut PyObject,
}

impl Copier {
    /// `copy._deepcopy_fallback(x, memo)`
    ///
    /// # Safety
    /// `x` and `memo` must point to live objects and the thread must be
    /// attached.
    unsafe fn fallback(
        copy_module: *mut PyObject,
        str_fallback: *mut PyObject,
        x: *mut PyObject,
        memo: *mut PyObject,
    ) -> PyResult<Owned> {
        let args = [copy_module, x, memo];
        // SAFETY: `args` holds three live objects; the callee does not keep
        // the array.
        unsafe {
            Owned::from_owned_ptr(PyObject_VectorcallMethod(
                str_fallback,
                args.as_ptr(),
                args.len(),
                ptr::null_mut(),
            ))
        }
    }

    /// Look up a copy made earlier.
    ///
    /// # Safety
    /// The thread must be attached.
    #[inline(always)]
    unsafe fn memo_get(&self, key: &MemoKey) -> PyResult<Option<Owned>> {
        let mut value = ptr::null_mut();
        // SAFETY: `memo` is an exact dict and `key.hash` is the hash of
        // `key.id`.
        let rc = unsafe {
            _PyDict_GetItemRef_KnownHash(self.memo.cast(), key.id.as_ptr(), key.hash, &mut value)
        };
        match rc {
            0 => Ok(None),
            // SAFETY: on success `value` is a new reference.
            1 => unsafe { Owned::from_owned_ptr(value).map(Some) },
            _ => Err(PyErr),
        }
    }

    /// # Safety
    /// The thread must be attached.
    #[inline(always)]
    unsafe fn memo_set(&self, key: &MemoKey, value: &Owned) -> PyResult<()> {
        // SAFETY: `memo` is an exact dict and `key.hash` is the hash of
        // `key.id`.
        let rc = unsafe {
            _PyDict_SetItem_KnownHash(self.memo, key.id.as_ptr(), value.as_ptr(), key.hash)
        };
        if rc < 0 { Err(PyErr) } else { Ok(()) }
    }

    /// Same as `copy._keep_alive()`: `memo[id(memo)].append(x)`
    ///
    /// # Safety
    /// `x` must point to a live object and the thread must be attached.
    unsafe fn memo_keep_alive(&self, x: *mut PyObject) -> PyResult<()> {
        // SAFETY: `memo` and `x` are live objects, and every new reference
        // is owned by an `Owned`.
        unsafe {
            let key = Owned::from_owned_ptr(PyLong_FromVoidPtr(self.memo.cast()))?;
            let mut list = ptr::null_mut();
            let list = match PyDict_GetItemRef(self.memo, key.as_ptr(), &mut list) {
                1 => Owned::from_owned_ptr(list)?,
                0 => {
                    let list = Owned::from_owned_ptr(PyList_New(0))?;
                    if PyDict_SetItem(self.memo, key.as_ptr(), list.as_ptr()) < 0 {
                        return Err(PyErr);
                    }
                    list
                }
                _ => return Err(PyErr),
            };
            if PyList_Append(list.as_ptr(), x) < 0 {
                return Err(PyErr);
            }
            Ok(())
        }
    }

    /// # Safety
    /// `x` must point to a live exact list and the thread must be attached.
    unsafe fn deepcopy_list(&self, x: *mut PyObject, key: &MemoKey) -> PyResult<Owned> {
        // SAFETY: `x` is a live list; `y` is a list owned by this function.
        // Its size is read again on every iteration, as copying an item can
        // run code that changes `y` through the memo.
        unsafe {
            // Shallow copy first, so that y is a valid list when it enters
            // the memo.
            let y = Owned::from_owned_ptr(PyList_GetSlice(x, 0, Py_ssize_t::MAX))?;
            self.memo_set(key, &y)?;
            let mut i = 0;
            while i < py_size(y.as_ptr()) {
                let item = Owned::from_owned_ptr(PyList_GetItemRef(y.as_ptr(), i))?;
                let copy = self.deepcopy(item.as_ptr())?;
                // PyList_SetItem() steals the reference, also on failure.
                if PyList_SetItem(y.as_ptr(), i, copy.into_raw()) < 0 {
                    return Err(PyErr);
                }
                i += 1;
            }
            Ok(y)
        }
    }

    /// `PyDict_Next()` returning strong references; fails if the size of the
    /// dict changed.
    ///
    /// # Safety
    /// `d` must point to a live exact dict, `pos` must be 0 or a position
    /// set by an earlier call for the same dict, and the thread must be
    /// attached.
    #[inline(always)]
    unsafe fn dict_next_ref(
        d: *mut PyObject,
        pos: &mut Py_ssize_t,
        size: Py_ssize_t,
    ) -> PyResult<Option<(Owned, Owned)>> {
        // SAFETY: `d` is a live dict, read while holding its critical
        // section.  The borrowed references returned by PyDict_Next() are
        // turned into strong references before the section is left.
        unsafe {
            with_critical_section(d, || {
                if (*d.cast::<PyDictObject>()).ma_used != size {
                    PyErr_SetString(
                        PyExc_RuntimeError,
                        c"dictionary changed size during iteration".as_ptr(),
                    );
                    return Err(PyErr);
                }
                let mut key = ptr::null_mut();
                let mut value = ptr::null_mut();
                if PyDict_Next(d, pos, &mut key, &mut value) == 0 {
                    return Ok(None);
                }
                Ok(Some((
                    Owned::from_borrowed_ptr(key),
                    Owned::from_borrowed_ptr(value),
                )))
            })
        }
    }

    /// # Safety
    /// `x` must point to a live exact dict and the thread must be attached.
    unsafe fn deepcopy_dict(&self, x: *mut PyObject, key: &MemoKey) -> PyResult<Owned> {
        // SAFETY: `x` is a live dict; `y` is a dict owned by this function.
        unsafe {
            let size = PyDict_Size(x);
            let y = Owned::from_owned_ptr(_PyDict_NewPresized(size))?;
            self.memo_set(key, &y)?;
            let mut pos = 0;
            while let Some((k, v)) = Self::dict_next_ref(x, &mut pos, size)? {
                let k = self.deepcopy(k.as_ptr())?;
                let v = self.deepcopy(v.as_ptr())?;
                // _PyDict_SetItem_Take2() steals both references, also on
                // failure.
                if _PyDict_SetItem_Take2(y.as_ptr().cast(), k.into_raw(), v.into_raw()) < 0 {
                    return Err(PyErr);
                }
            }
            Ok(y)
        }
    }

    /// # Safety
    /// `x` must point to a live exact tuple and the thread must be attached.
    unsafe fn deepcopy_tuple(&self, x: *mut PyObject, key: &MemoKey) -> PyResult<Owned> {
        // SAFETY: `x` is a live tuple, so its size and items do not change.
        // `y` is a new tuple of the same size whose slots are each filled
        // once; the tuple deallocator accepts empty slots if copying an item
        // fails.
        unsafe {
            let size = py_size(x);
            let y = Owned::from_owned_ptr(PyTuple_New(size))?;
            // y enters the memo only once complete: a tuple must never
            // change.
            let mut all_identical = true;
            for i in 0..size {
                let item = tuple_get_item(x, i);
                let copy = self.deepcopy(item)?;
                all_identical &= copy.as_ptr() == item;
                tuple_set_item(y.as_ptr(), i, copy);
            }
            if all_identical {
                // As in copy.py, a tuple of atomic items is not copied nor
                // memoized.
                return Ok(Owned::from_borrowed_ptr(x));
            }
            // Copying an item may already have copied x (self-referencing
            // tuple).
            if let Some(z) = self.memo_get(key)? {
                return Ok(z);
            }
            self.memo_set(key, &y)?;
            Ok(y)
        }
    }

    /// # Safety
    /// `x` must point to a live object and the thread must be attached.
    unsafe fn deepcopy(&self, x: *mut PyObject) -> PyResult<Owned> {
        // SAFETY: `x` is a live object for the duration of the call, `memo`
        // is an exact dict, and each branch passes `x` to the function for
        // its exact type.
        unsafe {
            if is_atomic(x) {
                return Ok(Owned::from_borrowed_ptr(x));
            }

            let id = Owned::from_owned_ptr(PyLong_FromVoidPtr(x.cast()))?;
            // Hashing an exact int cannot fail.
            let hash = PyObject_Hash(id.as_ptr());
            let key = MemoKey { id, hash };

            if let Some(y) = self.memo_get(&key)? {
                return Ok(y);
            }

            let tp = py_type(x);
            let is_list = tp == &raw mut PyList_Type;
            let is_dict = tp == &raw mut PyDict_Type;
            if !is_list && !is_dict && tp != &raw mut PyTuple_Type {
                drop(key);
                // PyType_Check(): classes with a custom metaclass
                if PyType_GetFlags(tp) & (Py_TPFLAGS_TYPE_SUBCLASS as std::ffi::c_ulong) != 0 {
                    return Ok(Owned::from_borrowed_ptr(x));
                }
                return Self::fallback(self.copy_module, self.str_fallback, x, self.memo);
            }

            let y = {
                let _guard = RecursionGuard::enter(c" in deepcopy")?;
                if is_list {
                    self.deepcopy_list(x, &key)?
                } else if is_dict {
                    self.deepcopy_dict(x, &key)?
                } else {
                    self.deepcopy_tuple(x, &key)?
                }
            };
            drop(key);

            if y.as_ptr() != x {
                // Make sure x lives at least as long as the memo.
                self.memo_keep_alive(x)?;
            }
            Ok(y)
        }
    }
}

/// Parse the arguments of `deepcopy(x, memo=None)`.
///
/// Returns borrowed references; `memo` is `NULL` if it was not given.
///
/// # Safety
/// `args`, `nargs` and `kwnames` must be the arguments of a
/// `METH_FASTCALL | METH_KEYWORDS` call.
unsafe fn parse_deepcopy_args(
    args: *const *mut PyObject,
    nargs: Py_ssize_t,
    kwnames: *mut PyObject,
) -> PyResult<(*mut PyObject, *mut PyObject)> {
    const PARAMETERS: [&CStr; 2] = [c"x", c"memo"];
    let mut values: [*mut PyObject; 2] = [ptr::null_mut(); 2];

    // SAFETY: `args` points to `nargs` positional arguments followed by one
    // argument for each name in the tuple `kwnames` (which may be `NULL`).
    // Keyword names are always strings.  The pointers passed to
    // PyErr_Format() match its format string.
    unsafe {
        if nargs as usize > values.len() {
            PyErr_Format(
                PyExc_TypeError,
                c"deepcopy() takes at most 2 arguments (%zd given)".as_ptr(),
                nargs,
            );
            return Err(PyErr);
        }
        // `args` may be NULL if there are no arguments, so do not build a
        // slice from it.
        for (i, value) in values.iter_mut().enumerate().take(nargs as usize) {
            *value = *args.add(i);
        }

        if !kwnames.is_null() {
            for i in 0..py_size(kwnames) {
                let name = tuple_get_item(kwnames, i);
                let Some(index) = PARAMETERS
                    .iter()
                    .position(|parameter| PyUnicode_EqualToUTF8(name, parameter.as_ptr()) != 0)
                else {
                    PyErr_Format(
                        PyExc_TypeError,
                        c"deepcopy() got an unexpected keyword argument '%U'".as_ptr(),
                        name,
                    );
                    return Err(PyErr);
                };
                if !values[index].is_null() {
                    PyErr_Format(
                        PyExc_TypeError,
                        c"argument for deepcopy() given by name ('%U') and position (%d)".as_ptr(),
                        name,
                        index as c_int + 1,
                    );
                    return Err(PyErr);
                }
                values[index] = *args.offset(nargs + i);
            }
        }

        if values[0].is_null() {
            PyErr_SetString(
                PyExc_TypeError,
                c"deepcopy() missing required argument 'x' (pos 1)".as_ptr(),
            );
            return Err(PyErr);
        }
    }
    Ok((values[0], values[1]))
}

/// # Safety
/// `module` must be the `_copy` module, `x` a live object and `memo` either
/// `NULL` or a live object.  The thread must be attached.
unsafe fn deepcopy_impl(
    module: *mut PyObject,
    x: *mut PyObject,
    memo: *mut PyObject,
) -> PyResult<Owned> {
    // SAFETY: `x` is a live object and so is `memo` unless it is `NULL`.
    // The module state was initialized by `copy_exec()` and is kept alive,
    // with the module, by the caller.
    unsafe {
        if is_atomic(x) {
            return Ok(Owned::from_borrowed_ptr(x));
        }
        let state = get_copy_state(module);
        let (copy_module, str_fallback) = ((*state).copy_module, (*state).str_fallback);

        if memo.is_null() || memo == &raw mut _Py_NoneStruct {
            let memo = Owned::from_owned_ptr(PyDict_New())?;
            let copier = Copier {
                copy_module,
                str_fallback,
                memo: memo.as_ptr(),
            };
            return copier.deepcopy(x);
        }
        if py_type(memo) != &raw mut PyDict_Type {
            // copy.py accepts any mapping as memo
            return Copier::fallback(copy_module, str_fallback, x, memo);
        }
        let copier = Copier {
            copy_module,
            str_fallback,
            memo,
        };
        copier.deepcopy(x)
    }
}

/// `_copy.deepcopy(x, memo=None)`
///
/// # Safety
/// Must be called by the interpreter with the `METH_FASTCALL | METH_KEYWORDS`
/// calling convention, with the `_copy` module as `module`.
pub unsafe extern "C" fn deepcopy(
    module: *mut PyObject,
    args: *mut *mut PyObject,
    nargs: Py_ssize_t,
    kwnames: *mut PyObject,
) -> *mut PyObject {
    // SAFETY: guaranteed by the calling convention; the arguments are
    // borrowed from the caller and stay alive during the call.
    let result = unsafe {
        parse_deepcopy_args(args, nargs, kwnames)
            .and_then(|(x, memo)| deepcopy_impl(module, x, memo))
    };
    into_return_value(result)
}

// ---------------------------------------------------------------------------
// Module definition

unsafe extern "C" fn copy_exec(module: *mut PyObject) -> c_int {
    // SAFETY: called by the interpreter with the new module, whose state is
    // zero-initialized.  A reference stored in the state before a failure
    // is released by `copy_clear()`.
    unsafe {
        let state = get_copy_state(module);
        (*state).str_fallback = PyUnicode_InternFromString(c"_deepcopy_fallback".as_ptr());
        if (*state).str_fallback.is_null() {
            return -1;
        }
        // Usually the partially initialized copy module, which imports _copy.
        (*state).copy_module = PyImport_ImportModule(c"copy".as_ptr());
        if (*state).copy_module.is_null() {
            return -1;
        }
    }
    0
}

unsafe extern "C" fn copy_traverse(
    module: *mut PyObject,
    visit: visitproc,
    arg: *mut c_void,
) -> c_int {
    // SAFETY: called by the garbage collector with the module and a valid
    // visit function.
    unsafe {
        let state = get_copy_state(module);
        if state.is_null() {
            return 0;
        }
        let copy_module = (*state).copy_module;
        if !copy_module.is_null()
            && let Some(visit) = visit
        {
            return visit(copy_module, arg);
        }
    }
    0
}

/// `Py_CLEAR()`
///
/// # Safety
/// `slot` must be valid for writes and hold `NULL` or an owned reference,
/// and the thread must be attached.
unsafe fn clear(slot: *mut *mut PyObject) {
    // SAFETY: the slot is emptied before the reference it held is released.
    unsafe {
        let object = slot.replace(ptr::null_mut());
        if !object.is_null() {
            decref(object);
        }
    }
}

unsafe extern "C" fn copy_clear(module: *mut PyObject) -> c_int {
    // SAFETY: called by the interpreter with the module.
    unsafe {
        let state = get_copy_state(module);
        if !state.is_null() {
            clear(&raw mut (*state).copy_module);
            clear(&raw mut (*state).str_fallback);
        }
    }
    0
}

unsafe extern "C" fn copy_free(module: *mut c_void) {
    // SAFETY: called by the interpreter with the module.
    unsafe {
        copy_clear(module.cast());
    }
}

/// Wrapper to store C API definitions, which contain raw pointers and are
/// modified by the interpreter, in a `static`.
#[repr(transparent)]
struct StaticDef<T>(UnsafeCell<T>);

// SAFETY: the definitions are only accessed by the interpreter, which
// synchronizes its own access to them.
unsafe impl<T> Sync for StaticDef<T> {}

static COPY_METHODS: [PyMethodDef; 2] = [
    PyMethodDef {
        ml_name: c"deepcopy".as_ptr() as *mut c_char,
        ml_meth: PyMethodDefFuncPointer {
            PyCFunctionFastWithKeywords: deepcopy,
        },
        ml_flags: METH_FASTCALL | METH_KEYWORDS,
        ml_doc: c"deepcopy($module, /, x, memo=None)\n\
                  --\n\
                  \n\
                  Deep copy operation on arbitrary Python objects.\n\
                  \n\
                  See the module's __doc__ string for more info."
            .as_ptr() as *mut c_char,
    },
    PyMethodDef::zeroed(),
];

static COPY_SLOTS: StaticDef<[PyModuleDef_Slot; 4]> = StaticDef(UnsafeCell::new([
    PyModuleDef_Slot {
        slot: PY_MOD_EXEC,
        value: copy_exec as unsafe extern "C" fn(*mut PyObject) -> c_int as *mut c_void,
    },
    PyModuleDef_Slot {
        slot: PY_MOD_MULTIPLE_INTERPRETERS,
        value: PY_MOD_PER_INTERPRETER_GIL_SUPPORTED,
    },
    PyModuleDef_Slot {
        slot: PY_MOD_GIL,
        value: PY_MOD_GIL_NOT_USED,
    },
    PyModuleDef_Slot {
        slot: 0,
        value: ptr::null_mut(),
    },
]));

static COPY_MODULE: StaticDef<PyModuleDef> = StaticDef(UnsafeCell::new(PyModuleDef {
    m_base: PyModuleDef_HEAD_INIT,
    m_name: c"_copy".as_ptr(),
    m_doc: c"Rust implementation of copy.deepcopy()".as_ptr(),
    m_size: size_of::<CopyState>() as Py_ssize_t,
    m_methods: &COPY_METHODS as *const PyMethodDef as *mut PyMethodDef,
    m_slots: COPY_SLOTS.0.get().cast(),
    m_traverse: Some(copy_traverse),
    m_clear: Some(copy_clear),
    m_free: Some(copy_free),
}));

#[unsafe(no_mangle)]
pub extern "C" fn PyInit__copy() -> *mut PyObject {
    // SAFETY: `COPY_MODULE` is a valid module definition with static
    // lifetime.
    unsafe { PyModuleDef_Init(COPY_MODULE.0.get()) }
}
