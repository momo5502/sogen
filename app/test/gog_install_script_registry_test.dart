import 'dart:convert';

import 'package:flutter_test/flutter_test.dart';
import 'package:sogen_app/src/gog/install_script_registry.dart';

Map<String, Object?> _setRegistry(Map<String, Object?> arguments, {List<String> languages = const ['*']}) => {
  'install': {'action': 'setRegistry', 'arguments': arguments},
  'languages': languages,
};

String? _registry(List<Map<String, Object?>> actions, {String language = 'en-US'}) => gogInstallScriptRegistry(
  utf8.encode(jsonEncode({'actions': actions})),
  language: language,
  productId: '42',
  guestInstallDirectory: r'C:\game',
);

void main() {
  test('converts the setRegistry steps into a .reg file in the 32-bit view', () {
    const machineKey = {'root': 'HKEY_LOCAL_MACHINE', 'subkey': r'SOFTWARE\Example Studio\Example Game'};
    const userKey = {'root': 'HKEY_CURRENT_USER', 'subkey': r'Software\Example Game'};

    expect(
      _registry([
        _setRegistry({...machineKey, 'valueName': 'Path', 'valueType': 'string', 'valueData': r'{app}\data'}),
        _setRegistry({...machineKey, 'valueName': 'Version', 'valueType': 'dword', 'valueData': r'$0012434f'}),
        _setRegistry({...machineKey, 'valueName': 'Installed', 'valueType': 'dword', 'valueData': '1'}),
        _setRegistry({...userKey, 'valueName': '', 'valueType': 'string', 'valueData': 'example'}),
        _setRegistry({...userKey, 'valueName': 'Id', 'valueType': 'binary', 'valueData': 'AQL/'}),
        _setRegistry({...userKey, 'valueName': 'Dir', 'valueType': 'expandString', 'valueData': '%A%'}),
        _setRegistry({'root': 'HKEY_CURRENT_USER', 'subkey': r'Software\Example Game\Empty'}),
      ]),
      [
        'Windows Registry Editor Version 5.00',
        '',
        r'[HKEY_LOCAL_MACHINE\SOFTWARE\WOW6432Node\Example Studio\Example Game]',
        r'"Path"="C:\\game\\data"',
        '"Version"=dword:0012434f',
        '"Installed"=dword:00000001',
        '',
        r'[HKEY_CURRENT_USER\Software\Example Game]',
        '@="example"',
        '"Id"=hex:01,02,ff',
        '"Dir"=hex(2):25,00,41,00,25,00,00,00',
        '',
        r'[HKEY_CURRENT_USER\Software\Example Game\Empty]',
        '',
      ].join('\r\n'),
    );
  });

  test('takes only the steps of the chosen language', () {
    Map<String, Object?> language(String name, List<String> languages) => _setRegistry({
      'root': 'HKEY_CURRENT_USER',
      'subkey': r'Software\Example Game',
      'valueName': 'Language',
      'valueType': 'string',
      'valueData': name,
    }, languages: languages);
    final actions = [
      language('English', ['en-US']),
      language('Deutsch', ['de-DE']),
    ];

    expect(_registry(actions, language: 'de-DE'), contains('"Language"="Deutsch"'));
    expect(_registry(actions, language: 'de-DE'), isNot(contains('English')));
    expect(_registry(actions, language: 'fr-FR'), isNull);
  });

  test('resolves GOG\'s placeholders, keeps GUIDs and leaves out values it cannot resolve', () {
    Map<String, Object?> value(String name, String data) => _setRegistry({
      'root': 'HKEY_CURRENT_USER',
      'subkey': r'Software\Example Game',
      'valueName': name,
      'valueType': 'string',
      'valueData': data,
    });
    final registry = _registry([
      value('Saves', r'{userdocs}\Example'),
      value('Product', '{productId}'),
      value('Guid', '{0D51AC2B-4F8C-4D35-9D2A-0C2C1F6E7A10}'),
      value('EscapedGuid', '{{0D51AC2B-4F8C-4D35-9D2A-0C2C1F6E7A10}'),
      value('Support', r'{supportDir}\Example'),
    ])!;

    expect(registry, contains(r'"Saves"="%USERPROFILE%\\Documents\\Example"'));
    expect(registry, contains('"Product"="42"'));
    expect(registry, contains('"Guid"="{0D51AC2B-4F8C-4D35-9D2A-0C2C1F6E7A10}"'));
    expect(registry, contains('"EscapedGuid"="{0D51AC2B-4F8C-4D35-9D2A-0C2C1F6E7A10}"'));
    expect(registry, isNot(contains('Support')));
  });

  test('escapes line breaks in value names and data', () {
    final registry = _registry([
      _setRegistry({
        'root': 'HKEY_CURRENT_USER',
        'subkey': r'Software\Example Game',
        'valueName': 'Two\nlines',
        'valueType': 'string',
        'valueData': 'first\r\nsecond',
      }),
    ]);

    expect(registry, contains(r'"Two\nlines"="first\r\nsecond"'));
  });

  test('a script that changes only files sets nothing', () {
    expect(
      _registry([
        {
          'install': {
            'action': 'savePath',
            'arguments': {'savePath': '{app}', 'type': 'folder'},
          },
        },
      ]),
      isNull,
    );
  });
}
