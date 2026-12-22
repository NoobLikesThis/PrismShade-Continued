interface GreetingProps {
   name: string | null;
   avatarUrl?: string | null;
   subtitle?: string;
   aside?: React.ReactNode;
}

function greeting(): string {
   const hour = new Date().getHours();

   if (hour < 12) return "Good morning";
   if (hour < 18) return "Good afternoon";

   return "Good evening";
}

// The hub heading: time-of-day greeting and Windows account name, with the accent
// picker in the trailing slot.
export function Greeting({ name, avatarUrl = null, subtitle, aside }: GreetingProps) {
   const initial = name?.trim().charAt(0).toUpperCase() ?? null;

   return (
      <header className="hub-head">
         <div className="hub-greeting">
            <span className="hub-greeting__avatar" aria-hidden="true">
               {avatarUrl ? <img src={avatarUrl} alt="" draggable={false} /> : (initial ?? "P")}
            </span>
            <div>
               <h1 className="hub-greeting__title">
                  {greeting()}
                  {name !== null ? `, ${name}` : ""}
               </h1>
               {subtitle !== undefined ? <p className="hub-greeting__sub">{subtitle}</p> : null}
            </div>
         </div>

         {aside !== undefined ? aside : null}
      </header>
   );
}
