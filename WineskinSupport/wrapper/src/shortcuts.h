/* What a wrapper's Windows offers to open: the shortcuts that installers and programs make. */
#import <Foundation/Foundation.h>

/* Something the wrapper can open. */
@interface Choice : NSObject
@property (copy) NSString *name;       /* a shortcut's name, or a program's file name */
@property (copy) NSString *program;    /* the program's Unix path, or a link that a program opens ("steam://rungameid/1") */
@property (copy) NSString *arguments;  /* nil for none */
@property (copy) NSString *directory;  /* the Unix path of the folder it starts in; nil for the program's own */
@property (copy) NSString *icon;       /* the Unix path of an icon file (.ico); nil for the program's own icon */
@property (readonly) BOOL isLink;
+ (Choice *)choiceWithProgram:(NSString *)path;
@end

/* Whether a string is a link ("scheme:...") rather than a path. */
BOOL IsProgramLink(NSString *string);

/* The Unix path of a file on the C: drive by its Windows path, whatever its case and by its short names too; nil
   when there is none. userFolder is the folder laid over C:\users\Wineskin. */
NSString *UnixPathOfWindowsPath(NSString *driveC, NSString *userFolder, NSString *windowsPath);

/* What a shortcut file (.lnk or .url) opens; nil for one that opens no program of the C: drive: a document, a web page,
   an uninstaller, a program of Windows' own, or one that isn't there. */
Choice *ReadShortcut(NSString *file, NSString *driveC, NSString *userFolder);

/* What the shortcuts on the Windows desktop and in the Start menu open, by name; each once. */
NSArray *ShortcutChoices(NSString *driveC, NSString *userFolder);
