# wasmedge_opencvmini

The `wasmedge_opencvmini` plug-in gives a guest a small set of OpenCV image
functions. The plug-in requires OpenCV 5.

## Matrix handles

A matrix handle is an `i32` that refers to a matrix that the plug-in keeps
for the guest.

- `imdecode` and each function that makes a new matrix, such as `blur` or
  `cvt_color`, return a new handle. The guest owns that handle.
- Every matrix gets its own handle. The value `0` is a valid handle.
- The plug-in does not give a handle out again, also after the guest
  releases it.
- A matrix stays in memory until the guest releases its handle or the module
  instance is deleted. Release each intermediate and final matrix when you
  do not need it anymore.
- A call with an unknown or released handle fails with a host function
  error, which traps the guest.
- The plug-in does not lock the pixels of a matrix. If two calls can use
  the same handle at the same time, and one of them writes the matrix, such
  as `rectangle`, run these calls one after the other.

Release a matrix with this function:

```text
wasmedge_opencvmini_release_mat(mat: i32) -> ()
```

Before this function was added, a new matrix replaced the earlier matrix of
the same type. A guest that was built for that behavior and never calls
`wasmedge_opencvmini_release_mat` now keeps every matrix that it makes until
the module instance is deleted.
