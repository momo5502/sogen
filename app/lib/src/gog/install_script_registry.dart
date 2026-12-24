import 'dart:convert';

import '../store/registry_file.dart';
import 'install_script.dart';

const _roots = {'HKEY_LOCAL_MACHINE', 'HKEY_CURRENT_USER', 'HKEY_CLASSES_ROOT', 'HKEY_USERS'};

/// The registry values the `setRegistry` steps of a game's `goggame-<productId>.script` set, as a `.reg` file, or null
/// if it sets none. Values Sogen cannot write are left out, since most games run without them.
String? gogInstallScriptRegistry(
  List<int> script, {
  required String language,
  required String productId,
  required String guestInstallDirectory,
}) {
  final placeholders = {
    'app': guestInstallDirectory,
    'productid': productId,
    'userdocs': r'%USERPROFILE%\Documents',
    'localappdata': r'%USERPROFILE%\AppData\Local',
  };

  final registry = RegistryFileBuilder();
  for (final step in InstallScript.steps(script, language)) {
    if (step case {'action': 'setRegistry', 'arguments': final Map<String, Object?> arguments}) {
      _setRegistry(registry, arguments, placeholders);
    }
  }
  return registry.isEmpty ? null : registry.build();
}

void _setRegistry(RegistryFileBuilder registry, Map<String, Object?> arguments, Map<String, String> placeholders) {
  String? argument(String name) => _resolve('${arguments[name] ?? ''}', placeholders);

  final root = argument('root')?.toUpperCase();
  final subkey = argument('subkey')?.replaceAll('/', r'\');
  final name = argument('valueName');
  final data = argument('valueData');
  if (!_roots.contains(root) || subkey == null || subkey.isEmpty || name == null || data == null) {
    return;
  }

  final path = '$root\\$subkey';
  switch (argument('valueType')?.toLowerCase()) {
    case '':
      registry.addKey(path);
    case 'string':
      registry.setString(path, name, data);
    case 'expandstring':
      registry.setExpandString(path, name, data);
    case 'dword':
      if (_parseInteger(data) case final value?) {
        registry.setDword(path, name, value);
      }
    case 'binary':
      if (_parseBase64(data) case final value?) {
        registry.setBinary(path, name, value);
      }
  }
}

/// GOG writes hexadecimal numbers as Pascal does, such as `$0012434f`.
int? _parseInteger(String text) => int.tryParse(text.replaceFirst(r'$', '0x'));

List<int>? _parseBase64(String text) {
  try {
    return base64.decode(text);
  } on FormatException {
    return null;
  }
}

/// Replaces `{app}` and the like, or returns null when [text] has a placeholder Sogen does not know. As in Inno Setup,
/// `{{` stands for a brace; a GUID in braces is no placeholder.
String? _resolve(String text, Map<String, String> placeholders) {
  var known = true;
  final resolved = text.replaceAllMapped(RegExp(r'\{\{|\{(\w+)\}'), (match) {
    final name = match[1];
    if (name == null) {
      return '{';
    }
    final replacement = placeholders[name.toLowerCase()];
    known = known && replacement != null;
    return replacement ?? '';
  });
  return known ? resolved : null;
}
