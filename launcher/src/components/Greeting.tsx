interface GreetingProps {
   name: string | null;
   subtitle?: string;
}

function greeting(): string {
   const hour = new Date().getHours();

   if (hour < 12) return "Good morning";
   if (hour < 18) return "Good afternoon";

   return "Good evening";
}

// The hub heading: time-of-day greeting and the account name. The avatar lives in
// the titlebar account chip, so it is not repeated here.
export function Greeting({ name, subtitle }: GreetingProps) {
   return (
      <header className="hub-head">
         <div className="hub-greeting">
            <div>
               <h1 className="hub-greeting__title">
                  {greeting()}
                  {name !== null ? `, ${name}` : ""}
               </h1>
               {subtitle !== undefined ? <p className="hub-greeting__sub">{subtitle}</p> : null}
            </div>
         </div>
      </header>
   );
}
