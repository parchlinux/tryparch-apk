// SPDX-License-Identifier: GPL-3.0-or-later
plugins {
    alias(libs.plugins.android.application)
    alias(libs.plugins.kotlin.android)
}

android {
    namespace = "com.parchlinux.tryparch"
    compileSdk = 35
    buildToolsVersion = "35.0.0"
    // Pinned NDK: see docs/ANDROID.md. Install via sdkmanager "ndk;27.0.12077973".
    ndkVersion = "27.0.12077973"

    defaultConfig {
        applicationId = "com.parchlinux.tryparch"
        minSdk = 30
        // targetSdk 28 is deliberate and load-bearing: since Android 10,
        // SELinux W^X blocks execve() of files in app-private writable
        // storage for apps targeting API 29+. tryparch is sideloaded
        // (GitHub Releases / F-Droid / parchlinux.com, not Google Play)
        // and must exec unpacked Parch binaries from files/r, so it
        // targets 28 while compiling against 35. Do not "fix" this
        // without an alternative exec strategy. See docs/ANDROID.md.
        targetSdk = 28
        versionCode = 4
        versionName = "0.3.1"

        ndk {
            abiFilters += listOf("arm64-v8a")
        }
        externalNativeBuild {
            cmake {
                cppFlags += listOf("-std=c++20", "-O3", "-Wall", "-Wextra")
                // libtryparch_host.so plus the shim executable and preload
                // library, both packaged into nativeLibraryDir (the shim is
                // named libparch-shim.so by CMake so AGP extracts it there).
                targets += listOf("tryparch_host", "parch-shim", "parch_exec_preload")
                val waylandDir = providers.gradleProperty("tryparch.waylandPrebuiltDir").orNull
                    ?: System.getenv("TRYPARCH_WAYLAND_PREBUILT_DIR")
                if (waylandDir != null) {
                    arguments += "-DTRYPARCH_WAYLAND_PREBUILT_DIR=$waylandDir"
                }
                val zstdDir = providers.gradleProperty("tryparch.zstdPrebuiltDir").orNull
                    ?: System.getenv("TRYPARCH_ZSTD_PREBUILT_DIR")
                if (zstdDir != null) {
                    arguments += "-DTRYPARCH_ZSTD_PREBUILT_DIR=$zstdDir"
                }
            }
        }
    }

    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
            version = "3.22.1"
        }
    }

    packaging {
        jniLibs {
            // Extract native libs (incl. libparch-shim.so) to
            // nativeLibraryDir so the shim is a real executable file.
            useLegacyPackaging = true
        }
        resources {
            excludes += "/META-INF/{AL2.0,LGPL2.1}"
        }
    }

    buildTypes {
        release {
            // Native code + sideload distribution; keep symbols/debuggability
            // for now. Revisit before any store submission.
            isMinifyEnabled = false
            isShrinkResources = false
        }
        debug {
            isMinifyEnabled = false
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    kotlinOptions {
        jvmTarget = "17"
    }
    lint {
        // targetSdk 28 triggers OldTargetApi by design (see above).
        disable += "OldTargetApi"
        abortOnError = false
    }
}

dependencies {
    implementation(libs.androidx.core.ktx)
    implementation(libs.androidx.appcompat)
    implementation(libs.material)
}
