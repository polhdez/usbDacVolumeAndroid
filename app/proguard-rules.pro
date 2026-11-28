# Native methods are looked up by name from libdacvolume.so.
-keepclasseswithmembernames class * {
    native <methods>;
}
