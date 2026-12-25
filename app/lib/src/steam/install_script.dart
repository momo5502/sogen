import '../store/registry_file.dart';
import 'key_values.dart';

/// The registry values a Steam game's `installscript.vdf` sets, as a `.reg` file, or null if it sets none. Steam
/// writes them while installing the game, and launchers look for them, such as Skyrim's for its installed path.
/// The format is documented in Steamworks' "Install Scripts", under "Registry".
String? installScriptRegistry(String installScript, String guestInstallDirectory, {String language = 'english'}) {
  final registry = KeyValues.parseText(installScript)['registry'];
  if (registry == null) {
    return null;
  }

  final file = RegistryFileBuilder();
  for (final MapEntry(key: path, value: key) in registry.sections) {
    file.addKey(path);
    for (final MapEntry(key: type, value: values) in key.sections) {
      for (final MapEntry(key: valueName, :value) in _valuesFor(values, language)) {
        final name = valueName == '(default)' ? '' : valueName;
        final text = _resolveFolders(value, guestInstallDirectory);
        if (type == 'dword') {
          file.setDword(path, name, int.tryParse(text) ?? 0);
        } else {
          file.setString(path, name, text);
        }
      }
    }
  }
  return file.build();
}

/// A value section can hold one subsection per language; Steam takes the game's language and falls back to English.
Iterable<MapEntry<String, String>> _valuesFor(KeyValues values, String language) sync* {
  final localized = values[language] ?? values['english'];
  for (final section in [values, ?localized]) {
    for (final MapEntry(:key, :value) in section.entries) {
      if (value is! KeyValues) {
        yield MapEntry(key, value.toString());
      }
    }
  }
}

/// Steam's folder names in a value, as the guest knows them. The install folder and its drive are the app's; the others
/// depend on the guest's user profile, so they become environment variables that Sogen expands when it imports the file.
String _resolveFolders(String value, String guestInstallDirectory) {
  final installDrive = guestInstallDirectory.length >= 2 && guestInstallDirectory[1] == ':'
      ? guestInstallDirectory.substring(0, 2)
      : 'C:';
  final folders = {
    'INSTALLDIR': guestInstallDirectory,
    'ROOTDRIVE': installDrive,
    'APPDATA': r'%USERPROFILE%\AppData\Roaming',
    'LOCALAPPDATA': r'%USERPROFILE%\AppData\Local',
    'USER_MYDOCS': r'%USERPROFILE%\Documents',
    'COMMON_MYDOCS': r'%SystemDrive%\Users\Public\Documents',
    'WINDIR': '%SystemRoot%',
    'STEAMPATH': r'%SystemDrive%\Program Files (x86)\Steam',
  };
  return value.replaceAllMapped(
    RegExp('%(${folders.keys.join('|')})%', caseSensitive: false),
    (match) => folders[match[1]!.toUpperCase()]!,
  );
}
