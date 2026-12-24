/**
 * Helpers for the artwork under `resources/images` that the device-page widgets
 * need but that may be missing from a given checkout.
 *
 * A static import (`import url from '.../foo.png'`) aborts the whole Vite build
 * when the file does not exist, which surfaces at the CMake level as
 * `MSB8066: device_page.stamp.rule ... exit code 1`. `import.meta.glob`
 * enumerates only the files that actually exist, so an asset that nobody has
 * committed yet degrades to "not rendered" instead of breaking the build.
 *
 * Keep the glob patterns narrow (one asset family per page): an `eager` glob over
 * the whole directory would pull every icon into the bundle.
 */

export type AssetModules = Record<string, string>;

/** Re-key an `import.meta.glob` result by bare file name, e.g. `foo.png`. */
export function toBasenameMap(modules: AssetModules): AssetModules {
  const map: AssetModules = {};
  for (const [path, value] of Object.entries(modules))
    map[path.slice(path.lastIndexOf('/') + 1)] = value;
  return map;
}

/** First name that resolves wins; returns '' when none of them exists. */
export function pickAsset(map: AssetModules, ...names: string[]): string {
  for (const name of names) {
    const value = map[name];
    if (value)
      return value;
  }
  return '';
}
