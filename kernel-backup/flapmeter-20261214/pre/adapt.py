# the code changes for an app without storyboards or an asset catalogue (run by build.sh on work/)
import os
def change(path, pairs):
    s = open(path).read()
    for a, b, n in pairs:
        assert s.count(a) == n, (path, a, s.count(a))
        s = s.replace(a, b)
    open(path, 'w').write(s)
os.remove('work/Controllers/UI/LoadingViewController.swift')
change('work/Delegates/SceneDelegate.swift', [("""        guard let _ = scene as? UIWindowScene else {
            return
        }
""", """        guard let windowScene = scene as? UIWindowScene else {
            return
        }
        Assets.shared.preloadAssets()
        let window = UIWindow(windowScene: windowScene)
        window.rootViewController = GameViewController()
        window.makeKeyAndVisible()
        self.window = window
""", 1)])
change('work/game/Assets.swift', [('    let sprites = SKTextureAtlas(named: "textures")\n', """    let sprites: SKTextureAtlas = {
        var images = [String: Any]()
        for path in Bundle.main.paths(forResourcesOfType: "png", inDirectory: "textures") {
            images[((path as NSString).lastPathComponent as NSString).deletingPathExtension] = UIImage(contentsOfFile: path)
        }
        return SKTextureAtlas(dictionary: images)
    }()
""", 1), ('import SpriteKit\n', 'import SpriteKit\nimport UIKit\n', 1)])
change('work/game/SettingsPanel.swift', [('SKTexture(imageNamed: ', 'Assets.shared.sprites.textureNamed(', 6)])
