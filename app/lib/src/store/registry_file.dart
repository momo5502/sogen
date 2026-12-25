import 'dart:typed_data';

/// Collects the registry values a store's install script sets into a `.reg` file. An empty value name is the key's
/// default value.
class RegistryFileBuilder {
  final _keys = <String, List<String>>{};

  bool get isEmpty => _keys.isEmpty;

  void addKey(String path) => _valuesOf(path);

  void setString(String path, String name, String value) => _set(path, name, '"${_escape(value)}"');

  void setExpandString(String path, String name, String value) {
    final data = ByteData(value.length * 2 + 2);
    for (final (index, unit) in value.codeUnits.indexed) {
      data.setUint16(index * 2, unit, Endian.little);
    }
    _set(path, name, 'hex(2):${_hex(data.buffer.asUint8List())}');
  }

  void setDword(String path, String name, int value) =>
      _set(path, name, 'dword:${value.toUnsigned(32).toRadixString(16).padLeft(8, '0')}');

  void setBinary(String path, String name, List<int> value) => _set(path, name, 'hex:${_hex(value)}');

  String build() => [
    'Windows Registry Editor Version 5.00',
    '',
    for (final MapEntry(key: path, value: values) in _keys.entries) ...['[$path]', ...values, ''],
  ].join('\r\n');

  List<String> _valuesOf(String path) => _keys.putIfAbsent(_view32(path), () => []);

  void _set(String path, String name, String data) =>
      _valuesOf(path).add('${name.isEmpty ? '@' : '"${_escape(name)}"'}=$data');

  /// The store clients install games as 32-bit programs, so what they write below `HKLM\Software` lands in the 32-bit
  /// view.
  static String _view32(String path) {
    const machineSoftware = r'hkey_local_machine\software\';
    if (!path.toLowerCase().startsWith(machineSoftware) ||
        path.toLowerCase().startsWith('${machineSoftware}wow6432node\\')) {
      return path;
    }
    return '${path.substring(0, machineSoftware.length)}WOW6432Node\\${path.substring(machineSoftware.length)}';
  }

  static String _escape(String text) =>
      text.replaceAll(r'\', r'\\').replaceAll('"', r'\"').replaceAll('\r', r'\r').replaceAll('\n', r'\n');

  static String _hex(List<int> bytes) => bytes.map((byte) => byte.toRadixString(16).padLeft(2, '0')).join(',');
}
