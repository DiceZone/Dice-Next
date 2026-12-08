plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

val releaseKeystore = System.getenv("ANDROID_KEYSTORE_PATH")?.takeIf { it.isNotBlank() }
// One ABI per APK, matching the bundled core: arm64-v8a (default), x86_64 or
// armeabi-v7a (32-bit TV boxes).
val targetAbi = System.getenv("DICENEXT_ANDROID_ABI")?.takeIf { it.isNotBlank() } ?: "arm64-v8a"
android {
    namespace = "zone.dice.dicenext"
    compileSdk = 35
    ndkVersion = "27.2.12479018"
    defaultConfig {
        applicationId = "zone.dice.dicenext"
        minSdk = 24
        targetSdk = 35
        versionCode = providers.environmentVariable("ANDROID_VERSION_CODE").orElse("8").get().toInt()
        versionName = providers.environmentVariable("ANDROID_VERSION_NAME").orElse("3.0.0-android").get()
        ndk {
            abiFilters += targetAbi
        }
    }
    signingConfigs {
        if (releaseKeystore != null) create("production") {
            storeFile = file(releaseKeystore)
            storePassword = System.getenv("ANDROID_KEYSTORE_PASSWORD")
            keyAlias = System.getenv("ANDROID_KEY_ALIAS")
            keyPassword = System.getenv("ANDROID_KEY_PASSWORD")
        }
    }
    buildTypes {
        getByName("debug") {
            isMinifyEnabled = false
        }
        release {
            isMinifyEnabled = false
            signingConfig = signingConfigs.findByName("production")
            proguardFiles(getDefaultProguardFile("proguard-android-optimize.txt"), "proguard-rules.pro")
        }
    }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    kotlinOptions { jvmTarget = "17" }
    buildFeatures { viewBinding = false }
    packaging {
        jniLibs { useLegacyPackaging = true }
    }
    sourceSets.getByName("main") {
        jniLibs.srcDirs("src/main/jniLibs")
        assets.srcDirs("src/main/assets")
    }
}

dependencies {
    implementation("androidx.core:core-ktx:1.15.0")
    implementation("androidx.activity:activity-ktx:1.9.3")
    implementation("androidx.appcompat:appcompat:1.7.0")
    implementation("androidx.webkit:webkit:1.12.1")
    implementation("com.google.android.material:material:1.12.0")
}
