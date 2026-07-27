# Audit Implementasi hev-socks5-tunnel (SiVPN Cepat)

**Tanggal Audit:** 2026-07-26  
**Auditor:** Senior Android NDK & JNI Engineer  
**Target Module:** `hev-socks5-tunnel` Native Engine & `com.sivpn.cepat.TProxyService`  

---

## 1. Ringkasan Eksekutif

Audit ini dilakukan untuk mengevaluasi integrasi native engine `hev-socks5-tunnel` dengan lapisan Kotlin (`com.sivpn.cepat.TProxyService` & `com.sivpn.cepat.hevsocks.HevManager`) berdasarkan aturan pada `hevsocks5tunnel.md` serta menganalisis langsung source C asli `hev-socks5-tunnel`.

---

## 2. Temuan Kritis: Diskrepan Kontrak JNI & Crash Risk

### A. Return Type Mismatch pada `TProxyStartService` dan `TProxyStopService`
- **Source C (`hev-jni.c`)**:
  ```c
  static JNINativeMethod native_methods[] = {
      { "TProxyStartService", "(Ljava/lang/String;I)V", (void *)native_start_service },
      { "TProxyStopService", "()V", (void *)native_stop_service },
      { "TProxyGetStats", "()[J", (void *)native_get_stats },
  };
  ```
  Di dalam C native, fungsi `TProxyStartService` dan `TProxyStopService` dideklarasikan mengembalikan tipe `void` (`V`).
- **Kotlin Wrapper (`TProxyService.kt`)**:
  ```kotlin
  external fun TProxyStartService(configPath: String, fd: Int): Boolean
  external fun TProxyStopService(): Boolean
  ```
- **Dampak Kritis**:
  Ketika `JNI_OnLoad` mengeksekusi `RegisterNatives`, JVM akan mencari method dengan signature `(Ljava/lang/String;I)V` pada kelas `com.sivpn.cepat.TProxyService`. Karena Kotlin me-render return `Boolean` menjadi signature `(Ljava/lang/String;I)Z`, terjadi mismatiks signature JNI. Hal ini menyebabkan `RegisterNatives` gagal dengan `NoSuchMethodError` atau menyebabkan undefined behavior/crash saat pendaftaran JNI!
- **Rekomendasi Perbaikan**:
  Ubah return type fungsi `external fun TProxyStartService` dan `external fun TProxyStopService` di Kotlin dari `Boolean` menjadi `Unit` (void).

---

### B. Metode Native `TProxyIsRunning` Tidak Ada pada C JNI
- **Kotlin Wrapper (`TProxyService.kt`)**:
  ```kotlin
  external fun TProxyIsRunning(): Boolean
  ```
- **Source C (`hev-jni.c`)**:
  Tabel `native_methods` pada `hev-jni.c` **TIDAK** mendaftarkan atau mengekspor fungsi `TProxyIsRunning`. Variable status `is_working` pada C bersifat `static` dan internal pada `hev-jni.c`.
- **Dampak Kritis**:
  Pemanggilan `TProxyIsRunning()` dari Kotlin akan selalu melempar `java.lang.UnsatisfiedLinkError`.
  Pada `TProxyService.kt` baris 98:
  ```kotlin
  try { if (isLibraryLoaded) TProxyIsRunning() else false } catch(e: Exception) { false }
  ```
  Karena `UnsatisfiedLinkError` adalah turunan dari `java.lang.Error` (bukan `java.lang.Exception`), blok `catch(e: Exception)` **gagal menangkap error ini**, sehingga aplikasi akan mengalami CRASH seketika saat `isServiceRunning()` dipanggil!
  Akibatnya, polling status pada `SiVpnService.kt` (baris 228) selalu gagal dan membuat VPN disconnect setelah 3 detik timeout.
- **Rekomendasi Perbaikan**:
  Kelola status berjalan (`isWorking` / `isRunning`) di Kotlin State layer (`TProxyService` / `HevManager`) berdasarkan pemanggilan `startServiceSafe` dan `stopServiceSafe`, atau jika diperlukan, tambahkan fungsi JNI resmi jika diperbolehkan. Sesuai aturan **Zero C Modification**, status harus dikelola secara presisi di Kotlin layer tanpa memanggil fungsi native yang tidak ada.

---

## 3. Audit Mock, Placeholder, dan Simulasi

| No | Lokasi Kode | Jenis Temuan | Deskripsi & Risiko |
| :--- | :--- | :--- | :--- |
| 1 | `TProxyService.kt` (Line 98) | Fallback Dummy Status | Menyembunyikan error method JNI yang hilang dengan try-catch `Exception` yang tidak mematikan error secara fail-fast. |
| 2 | `HevConfigWriter.kt` (Lines 23-25) | Hardcoded Network Config | Konfigurasi mapdns netmask dan cache-size bersifat hardcoded (`240.0.0.0/4`). Perlu disesuaikan agar dinamis sesuai preferensi DNS dari `SettingsManager`. |
| 3 | `SiVpnService.kt` (Lines 226-234) | Timeout Loop Gagal | Loop polling `HevManager.isRunning()` menggantung selama 3 detik karena `TProxyIsRunning` melempar `UnsatisfiedLinkError`, lalu dianggap gagal dan memicu auto-reconnect tanpa batas. |

---

## 4. Verifikasi Kompatibilitas Upstream & Manifest

- **Original C Source Code**: 100% Murni dan Utuh (0% Modifikasi pada `hev-socks5-tunnel`).
- **Skrip Kompilasi (`compile-hevtun.sh`)**:
  `-DPKGNAME=com/sivpn/cepat` sudah dikonfigurasi dengan tepat. `CLSNAME` secara default adalah `TProxyService`.
- **Lokasi Package Kotlin**:
  `com.sivpn.cepat.TProxyService` berada di package `com.sivpn.cepat` yang sesuai secara persis dengan target pemanggilan JNI `com/sivpn/cepat/TProxyService`.
- **Pemisahan Tanggung Jawab (SRP)**:
  - `TProxyService`: Pure JNI Singleton Wrapper.
  - `SiVpnService`: Controller VpnService Android, Coroutine, Notification, dan State Management.

---

## 5. Kesimpulan Audit

Native layer C `hev-socks5-tunnel` sudah 100% memenuhi kriteria upstream compatibility. Namun, terdapat **2 BUG KRITIS pada JNI Contract Kotlin** (`TProxyStartService` return type mismatch dan pemanggilan `TProxyIsRunning` yang tidak ada di native C) yang mengakibatkan aplikasi crash / VPN gagal berjalan.

---
