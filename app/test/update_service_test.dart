import 'package:fakelinux/services/update_service.dart';
import 'package:flutter_test/flutter_test.dart';

void main() {
  group('UpdateService.isNewer', () {
    test('higher patch, minor and major versions are newer', () {
      expect(UpdateService.isNewer('v0.1.1', '0.1.0'), isTrue);
      expect(UpdateService.isNewer('v0.2.0', '0.1.9'), isTrue);
      expect(UpdateService.isNewer('v1.0.0', '0.9.9'), isTrue);
    });

    test('the same or a lower version is not newer', () {
      expect(UpdateService.isNewer('v0.1.0', '0.1.0'), isFalse);
      expect(UpdateService.isNewer('v0.0.9', '0.1.0'), isFalse);
      expect(UpdateService.isNewer('v0.9.9', '1.0.0'), isFalse);
    });

    test('ignores the v prefix, build numbers and suffixes', () {
      expect(UpdateService.isNewer('V0.2.0', '0.1.0+1'), isTrue);
      expect(UpdateService.isNewer('v0.1.0', '0.1.0+7'), isFalse);
      expect(UpdateService.isNewer('v0.1.0-rc1', '0.1.0'), isFalse);
      expect(UpdateService.isNewer(' v0.1.1 ', '0.1.0'), isTrue);
    });

    test('missing components count as zero', () {
      expect(UpdateService.isNewer('v1', '0.9.9'), isTrue);
      expect(UpdateService.isNewer('v1.0', '1.0.0'), isFalse);
      expect(UpdateService.isNewer('v1.0.1', '1'), isTrue);
    });

    test('compares numerically, not as text', () {
      expect(UpdateService.isNewer('v0.10.0', '0.9.0'), isTrue);
      expect(UpdateService.isNewer('v0.9.0', '0.10.0'), isFalse);
    });

    test('garbage never counts as newer than a real version', () {
      expect(UpdateService.isNewer('latest', '0.1.0'), isFalse);
      expect(UpdateService.isNewer('', '0.1.0'), isFalse);
    });
  });
}
