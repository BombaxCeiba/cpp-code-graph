// alias fixture: the definition of the forward-declared target lives in this
// main file, which does not include the alias header. Parse-input DATA, never
// compiled.
namespace af
{
    namespace later
    {
        struct Late
        {
            int l;
        };
    }
}

int alias_def_marker() { return 0; }
